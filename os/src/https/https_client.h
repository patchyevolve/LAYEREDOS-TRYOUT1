#ifndef OPERTUR_VERIFIED_HTTPS_CLIENT_H
#define OPERTUR_VERIFIED_HTTPS_CLIENT_H
#include <stddef.h>
#include <stdint.h>
#define OPERTUR_HTTP_CAP (128U * 1024U + 8192U)
/* A blocking, already-connected socket with caller-set bounded timeouts.
 * Verification uses the required hostname and caller-provisioned CA anchors.
 * Return decrypted response byte count or a negative error. No plaintext fallback. */
int opertur_https_fetch(int fd, const char *hostname, const uint8_t *anchors,
                        size_t anchors_len, const char *request, size_t request_len,
                        uint8_t *response, size_t capacity, uint32_t *verify_flags);
/* Strict repository body: exact HTTP 200, one explicit Content-Length,
 * no transfer or content encoding and no bytes beyond the declared body. */
int opertur_http_repo_body(const uint8_t *response, size_t len, size_t *body_offset);
#endif
