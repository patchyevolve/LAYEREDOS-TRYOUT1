#ifndef OPERTUR_PKG_PATHS_H
#define OPERTUR_PKG_PATHS_H

/* Safe relative source components, and absolute destinations confined to the
 * package-managed /usr tree. Never normalize untrusted names: reject aliases. */
#define PKG_PATH_CAP 160
#define PKG_PATH_FILES 8
#define PKG_PATH_SRC_CAP 33
struct pkg_path_entry {
    char source[PKG_PATH_SRC_CAP];
    char dest[PKG_PATH_CAP];
};

static inline int pkg_path_alpha(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

static inline int pkg_path_component(const unsigned char* p, unsigned n) {
    if (!n || n > 56 || !pkg_path_alpha(*p)) return 0;
    for (unsigned i = 1; i < n; i++) {
        unsigned char c = p[i];
        if (!pkg_path_alpha(c) && c != '.' && c != '_' && c != '-') return 0;
    }
    return p[n - 1] != '.';
}

static inline int pkg_path_destination(const unsigned char* p, unsigned n) {
    if (n >= PKG_PATH_CAP || n < 10 || p[0] != '/' || p[1] != 'u' ||
        p[2] != 's' || p[3] != 'r' || p[4] != '/') return 0;
    unsigned mark = 5;
    while (mark < n && p[mark] != '/') mark++;
    if (mark == n) return 0;
    unsigned k = mark - 5;
    const unsigned char* group = p + 5;
    if (!((k == 3 && group[0] == 'b' && group[1] == 'i' && group[2] == 'n') ||
          (k == 3 && group[0] == 'l' && group[1] == 'i' && group[2] == 'b') ||
          (k == 5 && group[0] == 's' && group[1] == 'h' && group[2] == 'a' &&
           group[3] == 'r' && group[4] == 'e'))) return 0;
    unsigned depth = 0;
    for (unsigned start = mark + 1;;) {
        unsigned end = start;
        while (end < n && p[end] != '/') end++;
        if (++depth > 5 || !pkg_path_component(p + start, end - start)) return 0;
        if (end == n) return 1;
        start = end + 1;
    }
}

static inline int pkg_path_version(const char* p) {
    unsigned fields = 0;
    for (;;) {
        if (++fields > 4 || *p < '0' || *p > '9' ||
            (*p == '0' && p[1] >= '0' && p[1] <= '9')) return 0;
        unsigned digits = 0;
        do {
            if (++digits > 6) return 0;
            p++;
        } while (*p >= '0' && *p <= '9');
        if (!*p) return 1;
        if (*p++ != '.') return 0;
    }
}

/* Equality or parent/child paths cannot be owned by separate file entries. */
static inline int pkg_path_conflict(const char* a, const char* b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return (!*a && (!*b || *b == '/')) || (!*b && *a == '/');
}

/* Metadata grammar after format=system: one [files] section, no unknown lines.
 * Consumers must also require exactly one regular archive member per line. */
static inline int pkg_path_metadata(const unsigned char* p, const unsigned char* end,
                                    struct pkg_path_entry out[PKG_PATH_FILES]) {
    static const char heading[] = "[files]\n";
    if (end - p < (int)sizeof(heading) - 1) return -1;
    for (unsigned i = 0; i < sizeof heading - 1; i++)
        if (*p++ != (unsigned char)heading[i]) return -1;
    unsigned count = 0;
    while (p < end) {
        if (count == PKG_PATH_FILES) return -1;
        const unsigned char* name = p;
        while (p < end && *p != '=' && *p != '\n') p++;
        if (p == end || *p != '=' || p - name >= PKG_PATH_SRC_CAP ||
            !pkg_path_component(name, (unsigned)(p - name))) return -1;
        unsigned namelen = (unsigned)(p++ - name);
        const unsigned char* dest = p;
        while (p < end && *p != '\n') p++;
        if (p == end || !pkg_path_destination(dest, (unsigned)(p - dest))) return -1;
        for (unsigned i = 0; i < namelen; i++) out[count].source[i] = (char)name[i];
        out[count].source[namelen] = 0;
        for (unsigned i = 0; i < (unsigned)(p - dest); i++) out[count].dest[i] = (char)dest[i];
        out[count].dest[p - dest] = 0;
        for (unsigned i = 0; i < count; i++) {
            unsigned j = 0;
            while (out[i].source[j] && out[i].source[j] == out[count].source[j]) j++;
            if (out[i].source[j] == out[count].source[j] ||
                pkg_path_conflict(out[i].dest, out[count].dest)) return -1;
        }
        count++;
        p++;
    }
    return count ? (int)count : -1;
}
#endif
