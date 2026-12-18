#ifndef OPERTUR_PKG_REPO_FORMAT_H
#define OPERTUR_PKG_REPO_FORMAT_H

#include <stddef.h>
#include <stdint.h>

#define PKG_REPO_INDEX_MAX 16384U
#define PKG_REPO_CONFIG_MAX 1024U
#define PKG_REPO_ARCHIVE_MAX (128U * 1024U)
#define PKG_REPO_STATE_RECORD 151U
#define PKG_REPO_STATE_MAX (PKG_REPO_STATE_RECORD * 256U)

struct pkg_repo_config {
    char host[254], ca[65], key[33];
    unsigned port;
    uint8_t peer4[4], key_pin[32], ca_pin[32];
    int has_peer;
    uint64_t floor;
};
struct pkg_repo_index {
    uint64_t revision, expires;
    size_t size;
    char name[33], version[25];
    uint8_t digest[32];
    int found;
};

int pkg_repo_hex(const char *s, size_t n, uint8_t out[32]);
void pkg_repo_hex_encode(const uint8_t in[32], char out[65]);
int pkg_repo_name(const char *s);
int pkg_repo_parse_config(const uint8_t *data, size_t len, struct pkg_repo_config *config);
int pkg_repo_parse_index(const uint8_t *data, size_t len, const char *wanted,
                         uint64_t now, struct pkg_repo_index *index);
int pkg_repo_check_state(const uint8_t *data, size_t len, const uint8_t config_hash[32],
                         const uint8_t index_hash[32], uint64_t revision, int *advance);
int pkg_repo_make_state(char record[PKG_REPO_STATE_RECORD + 1], const uint8_t config[32],
                        const uint8_t index[32], uint64_t revision);
#endif
