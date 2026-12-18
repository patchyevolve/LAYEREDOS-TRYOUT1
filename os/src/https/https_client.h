#ifndef OPERTUR_VERIFIED_HTTPS_CLIENT_H
#define OPERTUR_VERIFIED_HTTPS_CLIENT_H
#include <stddef.h>
#include <stdint.h>
#define OPERTUR_HTTP_CAP (1024U * 1024U + 8192U)
/* A blocking, already-connected socket with caller-set bounded timeouts.
 * Verification uses the required hostname and caller-provisioned CA anchors.
 * Return verified response byte count or a negative error. Optional
 * authenticated_close is set only for a close-delimited TLS close_notify.
 * No plaintext fallback. */
int opertur_https_fetch(int fd, const char *hostname, const uint8_t *anchors,
                        size_t anchors_len, const char *request, size_t request_len,
                        uint8_t *response, size_t capacity, uint32_t *verify_flags,
                        int *authenticated_close);
/* Strict repository body: exact HTTP 200, one explicit Content-Length,
 * no transfer or content encoding and no bytes beyond the declared body. */
int opertur_http_repo_body(const uint8_t *response, size_t len, size_t *body_offset);
/* Public HTTP 200 download: an explicit length or an authenticated TLS
 * close. The returned span is the raw HTTP body; no content decoding. */
int opertur_http_download_body(const uint8_t *response, size_t len, int authenticated_close,
                               size_t *body_offset);
#endif
