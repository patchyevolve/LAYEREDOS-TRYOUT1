#include "pkg_repo_format.h"
#include <stdio.h>
#include <string.h>

#define REPO_INDEX_ENTRIES 64U
#define REPO_EXPIRY_WINDOW (7ULL * 86400)

static const char hex_digits[] = "0123456789abcdef";
struct slice { const char *ptr; size_t len; };
struct cursor { const char *p, *end; };

static int lower(char c) { return c >= 'a' && c <= 'z'; }
static int digit(char c) { return c >= '0' && c <= '9'; }
static int alnum(char c) { return lower(c) || digit(c); }

static int slice_eq(struct slice s, const char *lit) {
    return s.len == strlen(lit) && !memcmp(s.ptr, lit, s.len);
}

static int line(struct cursor *c, struct slice *s) {
    const char *p = c->p, *q = p;
    while (q < c->end && *q != '\n') {
        unsigned byte = (unsigned char)*q++;
        if (byte < 32 || byte > 126) return -1;
    }
    if (q == c->end || q == p) return -1;
    s->ptr = p;
    s->len = (size_t)(q - p);
    c->p = q + 1;
    return 0;
}

static int field(struct cursor *c, const char *prefix, struct slice *s) {
    size_t n = strlen(prefix);
    if (line(c, s) || s->len <= n || memcmp(s->ptr, prefix, n)) return -1;
    s->ptr += n;
    s->len -= n;
    return 0;
}

static int num(struct slice s, uint64_t *out, int padded) {
    uint64_t value = 0;
    if (!s.len || s.len > 20 || (!padded && s.len > 1 && s.ptr[0] == '0')) return -1;
    for (size_t i = 0; i < s.len; ++i) {
        char c = s.ptr[i];
        if (!digit(c) || value > (UINT64_MAX - (unsigned)(c - '0')) / 10) return -1;
        value = value * 10 + (unsigned)(c - '0');
    }
    *out = value;
    return 0;
}

static int hexval(char c) {
    if (digit(c)) return c - '0';
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

int pkg_repo_hex(const char *s, size_t n, uint8_t out[32]) {
    if (n != 64) return -1;
    for (unsigned i = 0; i < 32; ++i) {
        int a = hexval(s[2*i]), b = hexval(s[2*i+1]);
        if (a < 0 || b < 0) return -1;
        out[i] = (uint8_t)(a * 16 + b);
    }
    return 0;
}

void pkg_repo_hex_encode(const uint8_t in[32], char out[65]) {
    for (unsigned i = 0; i < 32; ++i) {
        out[2*i] = hex_digits[in[i] >> 4];
        out[2*i+1] = hex_digits[in[i] & 15];
    }
    out[64] = 0;
}

static int token(struct slice s, char *out, size_t cap, int dots) {
    if (!s.len || s.len >= cap || !alnum(s.ptr[0])) return -1;
    for (size_t i = 1; i < s.len; ++i)
        if (!alnum(s.ptr[i]) && s.ptr[i] != '-' && !(dots && s.ptr[i] == '.')) return -1;
    memcpy(out, s.ptr, s.len);
    out[s.len] = 0;
    return 0;
}

int pkg_repo_name(const char *s) {
    char name[33];
    return s && !token((struct slice){s, strlen(s)}, name, sizeof name, 0);
}

static int hostname(struct slice s, char out[254]) {
    if (!s.len || s.len > 253) return -1;
    size_t start = 0;
    for (size_t i = 0; i <= s.len; ++i) {
        if (i == s.len || s.ptr[i] == '.') {
            if (i == start || i - start > 63 || !alnum(s.ptr[start]) || !alnum(s.ptr[i-1])) return -1;
            start = i + 1;
        } else if (!alnum(s.ptr[i]) && s.ptr[i] != '-') return -1;
    }
    memcpy(out, s.ptr, s.len);
    out[s.len] = 0;
    return 0;
}

static int ipv4(struct slice s, uint8_t out[4]) {
    size_t start = 0, parts = 0;
    for (size_t i = 0; i <= s.len; ++i) {
        if (i != s.len && s.ptr[i] != '.') continue;
        uint64_t value;
        if (parts == 4 || num((struct slice){s.ptr + start, i - start}, &value, 0) || value > 255) return -1;
        out[parts++] = (uint8_t)value;
        start = i + 1;
    }
    return parts == 4 ? 0 : -1;
}

int pkg_repo_parse_config(const uint8_t *data, size_t len, struct pkg_repo_config *cfg) {
    if (!data || !len || len > PKG_REPO_CONFIG_MAX || !cfg) return -1;
    memset(cfg, 0, sizeof *cfg);
    struct cursor c = {(const char *)data, (const char *)data + len};
    struct slice s;
    uint64_t port;
    if (line(&c, &s) || !slice_eq(s, "OPERTUR-REPO-1") ||
        field(&c, "host=", &s) || hostname(s, cfg->host) ||
        field(&c, "port=", &s) || num(s, &port, 0) || !port || port > 65535 ||
        field(&c, "peer=", &s)) return -1;
    cfg->port = (unsigned)port;
    if (!slice_eq(s, "-")) {
        if (ipv4(s, cfg->peer4)) return -1;
        cfg->has_peer = 1;
    }
    if (field(&c, "ca=", &s) || s.ptr[0] != '/' || s.len < 2 ||
        token((struct slice){s.ptr + 1, s.len - 1}, cfg->ca + 1, sizeof cfg->ca - 1, 1) ||
        field(&c, "ca-sha256=", &s) || pkg_repo_hex(s.ptr, s.len, cfg->ca_pin) ||
        field(&c, "key=", &s) || token(s, cfg->key, sizeof cfg->key, 0) ||
        field(&c, "key-sha256=", &s) || pkg_repo_hex(s.ptr, s.len, cfg->key_pin) ||
        field(&c, "floor=", &s) || num(s, &cfg->floor, 0) || !cfg->floor ||
        c.p != c.end) return -1;
    cfg->ca[0] = '/';
    return 0;
}

static int columns(struct slice s, struct slice out[4]) {
    size_t start = 0, count = 0;
    for (size_t i = 0; i <= s.len; ++i) {
        if (i != s.len && s.ptr[i] != ' ') continue;
        if (i == start || count == 4) return -1;
        out[count++] = (struct slice){s.ptr + start, i - start};
        start = i + 1;
    }
    return count == 4 ? 0 : -1;
}

int pkg_repo_parse_index(const uint8_t *data, size_t len, const char *wanted,
                         uint64_t now, struct pkg_repo_index *idx) {
    if (!data || !len || len > PKG_REPO_INDEX_MAX || !pkg_repo_name(wanted) || !idx) return -1;
    memset(idx, 0, sizeof *idx);
    struct cursor c = {(const char *)data, (const char *)data + len};
    struct slice s, f[4];
    if (line(&c, &s) || !slice_eq(s, "OPERTUR-INDEX-1") ||
        field(&c, "revision=", &s) || num(s, &idx->revision, 0) || !idx->revision ||
        field(&c, "expires=", &s) || num(s, &idx->expires, 0)) return -1;
    if (!now || idx->expires <= now || idx->expires - now > REPO_EXPIRY_WINDOW) return -2;
    char prior[33] = "";
    unsigned count = 0;
    while (c.p < c.end) {
        uint64_t size;
        char name[33], version[25];
        uint8_t digest[32];
        if (++count > REPO_INDEX_ENTRIES || line(&c, &s) || columns(s, f) ||
            token(f[0], name, sizeof name, 0) || token(f[1], version, sizeof version, 1) ||
            strcmp(name, prior) <= 0 || num(f[2], &size, 0) ||
            !size || size > PKG_REPO_ARCHIVE_MAX || size % 512 ||
            pkg_repo_hex(f[3].ptr, f[3].len, digest)) return -1;
        strcpy(prior, name);
        if (strcmp(wanted, name)) continue;
        idx->found = 1;
        idx->size = (size_t)size;
        strcpy(idx->name, name);
        strcpy(idx->version, version);
        memcpy(idx->digest, digest, sizeof digest);
    }
    return count ? 0 : -1;
}

int pkg_repo_check_state(const uint8_t *data, size_t len, const uint8_t config_hash[32],
                         const uint8_t index_hash[32], uint64_t revision, int *advance) {
    if (!advance || !revision || len > PKG_REPO_STATE_MAX || len % PKG_REPO_STATE_RECORD) return -1;
    uint64_t last = 0;
    uint8_t hash[32] = {0};
    for (size_t off = 0; off < len; off += PKG_REPO_STATE_RECORD) {
        const char *p = (const char *)data + off;
        uint64_t next;
        uint8_t config[32];
        if (p[20] != ' ' || p[85] != ' ' || p[150] != '\n' ||
            num((struct slice){p, 20}, &next, 1) || next <= last ||
            pkg_repo_hex(p + 21, 64, config) || memcmp(config, config_hash, 32) ||
            pkg_repo_hex(p + 86, 64, hash)) return -1;
        last = next;
    }
    if (revision < last || (revision == last && memcmp(hash, index_hash, 32))) return -2;
    *advance = revision > last;
    return *advance && len == PKG_REPO_STATE_MAX ? -1 : 0;
}

int pkg_repo_make_state(char record[PKG_REPO_STATE_RECORD + 1], const uint8_t config[32],
                        const uint8_t index[32], uint64_t revision) {
    char a[65], b[65];
    pkg_repo_hex_encode(config, a);
    pkg_repo_hex_encode(index, b);
    return snprintf(record, PKG_REPO_STATE_RECORD + 1, "%020llu %s %s\n",
                    (unsigned long long)revision, a, b) == PKG_REPO_STATE_RECORD ? 0 : -1;
}
