#include <time.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include "https_client.h"

struct timed_socket { int fd; uint64_t start; };

static int socket_time(uint64_t *ms) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) || now.tv_sec < 0 || now.tv_nsec < 0) return -1;
    *ms = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
    return 0;
}

static int socket_expired(const struct timed_socket *io) {
    uint64_t now;
    return socket_time(&now) || now < io->start || now - io->start >= 60000;
}

static int socket_tx(void *context, const unsigned char *data, size_t n) {
    struct timed_socket *io = context;
    if (socket_expired(io)) return MBEDTLS_ERR_SSL_TIMEOUT;
    int r = send(io->fd, data, n, 0);
    return r < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : r;
}
static int socket_rx(void *context, unsigned char *data, size_t n) {
    struct timed_socket *io = context;
    if (socket_expired(io)) return MBEDTLS_ERR_SSL_TIMEOUT;
    int r = recv(io->fd, data, n, 0);
    return r < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : r;
}

static int case_name(const uint8_t *name, size_t n, const char *literal) {
    size_t i = 0;
    for (; i < n && literal[i]; ++i) {
        unsigned c = name[i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != (unsigned char)literal[i]) return 0;
    }
    return i == n && !literal[i];
}

/* HTTP/1.x bounded framing: 1 complete, 2 close-framed, 0 incomplete.
 * Unsupported transfer encodings and ambiguous lengths fail closed. */
enum frame_mode { HTTP_TRANSPORT, HTTP_REPOSITORY, HTTP_DOWNLOAD };

static int frame(const uint8_t *p, size_t n, size_t cap,
                 enum frame_mode mode, size_t *body_offset) {
    size_t end = 0;
    while (end + 1 < n && (p[end] != '\r' || p[end+1] != '\n')) ++end;
    if (end + 1 >= n) return n >= 8192 ? -1 : 0;
    if (end < 12 || memcmp(p, "HTTP/1.", 7) || (p[7] != '0' && p[7] != '1') ||
        p[8] != ' ' || p[9] < '2' || p[9] > '5' ||
        p[10] < '0' || p[10] > '9' || p[11] < '0' || p[11] > '9') return -1;
    if (mode != HTTP_TRANSPORT && (memcmp(p + 9, "200", 3) || (end > 12 && p[12] != ' '))) return -1;
    int no_body = !memcmp(p + 9, "204", 3) || !memcmp(p + 9, "304", 3);
    size_t length = 0, pos = end + 2;
    int have_length = 0;
    for (;;) {
        if (pos > 8192) return -1;
        end = pos;
        while (end + 1 < n && (p[end] != '\r' || p[end+1] != '\n')) ++end;
        if (end + 1 >= n) return n >= 8192 ? -1 : 0;
        if (end == pos) {
            size_t head = end + 2;
            if (no_body) { have_length = 1; length = 0; }
            if (body_offset) *body_offset = head;
            if (!have_length) return mode == HTTP_REPOSITORY ? -1 : 2;
            if (length > cap - head || n > head + length) return -1;
            return n == head + length;
        }
        size_t colon = pos;
        while (colon < end && p[colon] != ':') ++colon;
        if (colon == pos || colon == end || p[pos] <= ' ' || p[colon-1] <= ' ') return -1;
        if (case_name(p + pos, colon - pos, "transfer-encoding") ||
            (mode == HTTP_REPOSITORY && case_name(p + pos, colon - pos, "content-encoding"))) return -1;
        if (case_name(p + pos, colon - pos, "content-length")) {
            if (have_length) return -1;
            have_length = 1;
            size_t k = colon + 1, edge = end;
            while (k < edge && (p[k] == ' ' || p[k] == '\t')) ++k;
            while (edge > k && (p[edge-1] == ' ' || p[edge-1] == '\t')) --edge;
            if (k == edge) return -1;
            for (; k < edge; ++k) {
                if (p[k] < '0' || p[k] > '9') return -1;
                unsigned digit = (unsigned)(p[k] - '0');
                if (length > cap/10 || (length == cap/10 && digit > cap%10)) return -1;
                length = length * 10 + digit;
            }
        }
        pos = end + 2;
    }
}

int opertur_http_repo_body(const uint8_t *response, size_t len, size_t *body_offset) {
    if (!response || !body_offset || !len || len > OPERTUR_HTTP_CAP) return -1;
    return frame(response, len, len, HTTP_REPOSITORY, body_offset) == 1 ? 0 : -1;
}

int opertur_http_download_body(const uint8_t *response, size_t len, int authenticated_close,
                               size_t *body_offset) {
    if (!response || !body_offset || !len || len > OPERTUR_HTTP_CAP) return -1;
    const int state = frame(response, len, len, HTTP_DOWNLOAD, body_offset);
    /* Hash the bytes received, not a decoded representation. A
     * close-delimited response needs TLS close_notify, never bare TCP EOF. */
    return state == 1 || (state == 2 && authenticated_close) ? 0 : -1;
}

int opertur_https_fetch(int fd, const char *hostname, const uint8_t *anchors,
                        size_t anchors_len, const char *request, size_t request_len,
                        uint8_t *response, size_t capacity, uint32_t *verify_flags,
                        int *authenticated_close) {
    if (verify_flags) *verify_flags = 0;
    if (authenticated_close) *authenticated_close = 0;
    struct timed_socket io = {.fd = fd};
    if (fd < 0 || !hostname || !*hostname || !anchors || !anchors_len ||
        !request || !request_len || request_len > 8192 || !response || !capacity ||
        capacity > OPERTUR_HTTP_CAP || socket_time(&io.start) || opertur_tls_platform_time(NULL) < 0 ||
        psa_crypto_init() != PSA_SUCCESS) return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config cfg;
    mbedtls_x509_crt ca;
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&cfg);
    mbedtls_x509_crt_init(&ca);
    int r = mbedtls_x509_crt_parse(&ca, anchors, anchors_len);
    if (r != 0) {
        if (r > 0) r = MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
        goto done;
    }
    r = mbedtls_ssl_config_defaults(&cfg, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (r) goto done;
    mbedtls_ssl_conf_min_tls_version(&cfg, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_authmode(&cfg, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&cfg, &ca, NULL);
    r = mbedtls_ssl_setup(&ssl, &cfg);
    if (r) goto done;
    r = mbedtls_ssl_set_hostname(&ssl, hostname);
    if (r) goto done;
    mbedtls_ssl_set_bio(&ssl, &io, socket_tx, socket_rx, NULL);
    r = mbedtls_ssl_handshake(&ssl);
    uint32_t flags = mbedtls_ssl_get_verify_result(&ssl);
    if (verify_flags) *verify_flags = flags;
    if (r) goto done;
    if (flags) { r = MBEDTLS_ERR_X509_CERT_VERIFY_FAILED; goto done; }
    for (size_t n = 0; n < request_len; ) {
        r = mbedtls_ssl_write(&ssl, (const unsigned char *)request + n, request_len - n);
        if (r <= 0) { if (!r) r = MBEDTLS_ERR_SSL_INTERNAL_ERROR; goto done; }
        n += (size_t)r;
    }
    size_t used = 0;
    int state = 0;
    while (used < capacity) {
        r = mbedtls_ssl_read(&ssl, response + used, capacity - used);
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY && state == 2) {
            if (authenticated_close) *authenticated_close = 1;
            r = (int)used;
            goto finished;
        }
        if (r <= 0) { if (!r) r = MBEDTLS_ERR_SSL_INTERNAL_ERROR; goto done; }
        used += (size_t)r;
        state = frame(response, used, capacity, HTTP_TRANSPORT, NULL);
        if (state == 1) { r = (int)used; goto finished; }
        if (state < 0) break;
    }
    r = MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
    goto done;
finished:
    (void)mbedtls_ssl_close_notify(&ssl);
done:
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&cfg);
    mbedtls_x509_crt_free(&ca);
    return r;
}
