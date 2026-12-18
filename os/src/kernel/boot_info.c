#include "boot_info.h"
#include "kernel.h"

#define MB2_INFO_MAX (1024 * 1024)
#define MB2_MMAP_TAG 6
#define MB2_FRAMEBUFFER_TAG 8
#define MB2_MODULE_TAG 3
#define MB2_CMDLINE_TAG 1
#define MB2_EFI64_TAG 12
#define MB2_ACPI_OLD_TAG 14
#define MB2_ACPI_NEW_TAG 15
#define MB2_EFI_BOOT_SERVICES_TAG 18
#define ACPI_V1_RSDP_SIZE 20
#define ACPI_V2_RSDP_SIZE 36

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
static int efi64, native_secure;
static int update_trial = -1;
static boot_fb_t fb;

/* Multiboot2 type 8: fixed 32-byte prefix, then six direct RGB bytes.
 * Unsupported modes are not boot errors; COM1 remains available. */
static void copy_framebuffer(const mb2_tag_t* tag) {
    const uint8_t* p = (const uint8_t*)tag;
    if (tag->size < 38 || p[29] != 1 || p[28] != 32 ||
        p[33] != 8 || p[35] != 8 || p[37] != 8 ||
        p[32] > 24 || p[34] > 24 || p[36] > 24) return;
    uint32_t r = 0xffU << p[32], g = 0xffU << p[34], b = 0xffU << p[36];
    if ((r & g) || (r & b) || (g & b)) return;
    kmemcpy(&fb.addr, p + 8, sizeof(fb.addr));
    kmemcpy(&fb.pitch, p + 16, sizeof(fb.pitch));
    kmemcpy(&fb.width, p + 20, sizeof(fb.width));
    kmemcpy(&fb.height, p + 24, sizeof(fb.height));
    fb.bpp = p[28]; fb.red = p[32]; fb.green = p[34]; fb.blue = p[36];
}

const boot_fb_t* boot_info_framebuffer(void) { return fb.addr ? &fb : NULL; }
static uint8_t rsdp[ACPI_V2_RSDP_SIZE];
static uint32_t rsdp_size;

static int checksum_ok(const uint8_t* data, uint32_t n) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < n; i++) sum += data[i];
    return sum == 0;
}

/* GRUB's tag storage is reclaimable after parsing. Preserve the ACPI
 * pointer structure itself, rather than retaining a live tag pointer. */
static void copy_rsdp(const mb2_tag_t* tag) {
    int extended = tag->type == MB2_ACPI_NEW_TAG;
    uint32_t n = extended ? ACPI_V2_RSDP_SIZE : ACPI_V1_RSDP_SIZE;
    const uint8_t* data = (const uint8_t*)(tag + 1);
    if (rsdp_size >= n || tag->size < 8 + n || kmemcmp(data, "RSD PTR ", 8) ||
        !checksum_ok(data, ACPI_V1_RSDP_SIZE))
        return;
    if (extended) {
        uint32_t length;
        kmemcpy(&length, data + 20, sizeof(length));
        if (data[15] < 2 || length != n || !checksum_ok(data, n)) return;
    } else if (data[15] >= 2) {
        /* Keep an ACPI 1.0 copy usable even if firmware's RSDP has a
         * newer revision but GRUB also supplies its legacy prefix. */
        kmemcpy(rsdp, data, n);
        rsdp[15] = 0;
        rsdp[8] += data[15];
        rsdp_size = n;
        return;
    }
    kmemcpy(rsdp, data, n);
    rsdp_size = n;
}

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
            int diag = mode == BOOT_DIAG_LIVE || mode == BOOT_DIAG_PANIC;
            if (diag != !!opertur_diag_build || (diag && !efi64)) return ERR_INVAL;
            int uefi_install = mode == BOOT_UEFI_INSTALL || mode == BOOT_UEFI_NVME_INSTALL;
            if (tag->size != 8 || p + 8 != end || !count ||
                ((mode == BOOT_INSTALL || uefi_install) != (module_start != 0)))
                return ERR_INVAL;
            if (efi64 ? (mode != BOOT_LIVE && !diag && !uefi_install &&
                         mode != BOOT_UEFI_DISK)
                      : (uefi_install || mode == BOOT_UEFI_DISK))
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
            if (bounded_string_eq(text, n, "opertur.uefi-install")) mode = BOOT_UEFI_INSTALL;
            if (bounded_string_eq(text, n, "opertur.uefi-nvme-install"))
                mode = BOOT_UEFI_NVME_INSTALL;
            if (bounded_string_eq(text, n, "opertur.uefi-disk")) mode = BOOT_UEFI_DISK;
            if (bounded_string_eq(text, n, "opertur.diag-live")) mode = BOOT_DIAG_LIVE;
            if (bounded_string_eq(text, n, "opertur.diag-secure")) {
                mode = BOOT_DIAG_LIVE;
                native_secure = 1;
            }
            if (bounded_string_eq(text, n, "opertur.secure-nvme-install")) {
                mode = BOOT_UEFI_NVME_INSTALL;
                native_secure = 1;
            }
            if (bounded_string_eq(text, n, "opertur.secure-disk")) {
                mode = BOOT_UEFI_DISK;
                native_secure = 1;
            }
            if (bounded_string_eq(text, n, "opertur.secure-trial-a") ||
                bounded_string_eq(text, n, "opertur.secure-trial-b")) {
                mode = BOOT_UEFI_DISK;
                native_secure = 1;
                update_trial = bounded_string_eq(text, n, "opertur.secure-trial-b");
            }
            if (bounded_string_eq(text, n, "opertur.diag-panic")) mode = BOOT_DIAG_PANIC;
        } else if (tag->type == MB2_FRAMEBUFFER_TAG) {
            copy_framebuffer(tag);
        } else if (tag->type == MB2_EFI64_TAG) {
            if (tag->size != 16) return ERR_INVAL;
            efi64 = 1;
        } else if (tag->type == MB2_EFI_BOOT_SERVICES_TAG) {
            /* The kernel owns the machine only after ExitBootServices. */
            return ERR_INVAL;
        } else if (tag->type == MB2_ACPI_NEW_TAG || tag->type == MB2_ACPI_OLD_TAG) {
            copy_rsdp(tag);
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
int boot_info_is_efi(void) { return efi64; }
int boot_info_native_secure(void) { return native_secure; }
int boot_info_update_trial(void) { return update_trial; }
const void* boot_info_acpi_rsdp(void) { return rsdp_size ? rsdp : NULL; }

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
