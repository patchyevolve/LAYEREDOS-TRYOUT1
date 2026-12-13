#include "boot_info.h"
#include "kernel.h"

#define MB2_INFO_MAX (1024 * 1024)
#define MB2_MMAP_TAG 6
#define MB2_MODULE_TAG 3
#define MB2_CMDLINE_TAG 1

typedef struct {
    uint32_t type, size;
} mb2_tag_t;

typedef struct {
    uint64_t addr, len;
    uint32_t type, reserved;
} mb2_mmap_t;

static hal_mmap_entry_t entries[MAX_MMAP_ENTRIES];
static int count;
static enum boot_mode mode;
static uint64_t module_start, module_end;

static int bounded_string_eq(const char* s, uint32_t n, const char* word) {
    size_t len = kstrlen(word);
    return n > len && s[len] == 0 && kmemcmp(s, word, len) == 0;
}

err_t boot_info_parse(uint64_t address) {
    if ((address & 7) || address < 0x1000 || address >= BOOT_IDENTITY_LIMIT - 8)
        return ERR_INVAL;
    uint32_t size = *(const uint32_t*)address;
    if (size < 16 || size > MB2_INFO_MAX || size > BOOT_IDENTITY_LIMIT - address)
        return ERR_INVAL;

    uintptr_t end = address + size;
    for (uintptr_t p = address + 8; p <= end - 8; ) {
        const mb2_tag_t* tag = (const mb2_tag_t*)p;
        if (tag->size < 8 || tag->size > end - p) return ERR_INVAL;
        if (tag->type == 0) {
            if (tag->size != 8 || p + 8 != end || !count ||
                (mode == BOOT_INSTALL) != (module_start != 0))
                return ERR_INVAL;
            if (module_start && !boot_info_range_is_ram(module_start, module_end))
                return ERR_INVAL;
            return ERR_OK;
        }

        if (tag->type == MB2_CMDLINE_TAG) {
            const char* text = (const char*)(tag + 1);
            uint32_t n = tag->size - 8;
            if (bounded_string_eq(text, n, "opertur.live")) mode = BOOT_LIVE;
            if (bounded_string_eq(text, n, "opertur.install")) mode = BOOT_INSTALL;
        } else if (tag->type == MB2_MODULE_TAG) {
            if (module_start || tag->size < 17) return ERR_INVAL;
            const uint32_t* words = (const uint32_t*)(tag + 1);
            if (!bounded_string_eq((const char*)(words + 2), tag->size - 16,
                                   "opertur.install-image"))
                return ERR_INVAL;
            module_start = words[0];
            module_end = words[1];
            if (module_start < 0x100000 || module_end <= module_start ||
                module_end > BOOT_IDENTITY_LIMIT)
                return ERR_INVAL;
        } else if (tag->type == MB2_MMAP_TAG) {
            if (count || tag->size < 16) return ERR_INVAL;
            uint32_t stride = *(const uint32_t*)(tag + 1);
            if (stride < sizeof(mb2_mmap_t) || (tag->size - 16) % stride)
                return ERR_INVAL;
            for (uint32_t off = 16; off < tag->size; off += stride) {
                const mb2_mmap_t* e = (const mb2_mmap_t*)(p + off);
                if (!e->len || e->addr >= BOOT_IDENTITY_LIMIT) continue;
                if (count == MAX_MMAP_ENTRIES) return ERR_NOSPACE;
                uint64_t top = e->len > BOOT_IDENTITY_LIMIT - e->addr
                            ? BOOT_IDENTITY_LIMIT : e->addr + e->len;
                entries[count++] = (hal_mmap_entry_t){e->addr, top, e->type};
            }
        }
        p += ((uint64_t)tag->size + 7) & ~7ULL;
    }
    return ERR_INVAL;
}

int boot_info_has_mmap(void) { return count != 0; }

int boot_info_mmap(hal_mmap_entry_t* out, int max) {
    int n = count < max ? count : max;
    for (int i = 0; i < n; i++) out[i] = entries[i];
    return n;
}

int boot_info_range_is_ram(uint64_t start, uint64_t end) {
    if (end <= start) return 0;
    int covered = 0;
    for (int i = 0; i < count; i++) {
        const hal_mmap_entry_t* e = &entries[i];
        if (e->type == 1 && start >= e->start && end <= e->end) covered = 1;
        if (e->type != 1 && start < e->end && end > e->start) return 0;
    }
    return covered;
}

enum boot_mode boot_info_mode(void) { return mode; }
uint64_t boot_info_module_start(void) { return module_start; }
uint64_t boot_info_module_end(void) { return module_end; }
