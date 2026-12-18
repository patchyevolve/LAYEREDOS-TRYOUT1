#ifndef BOOT_INFO_H
#define BOOT_INFO_H

#include "types.h"
#include "hal.h"
#include "boot_limits.h"

#define MULTIBOOT2_MAGIC 0x36D76289UL
#define NATIVE_EFI_DIAG_MAGIC 0x3653424FUL
#define BOOT_IDENTITY_LIMIT OPERTUR_BOOT_DIRECT_LIMIT

enum boot_mode {
    BOOT_NORMAL,
    BOOT_LIVE,
    BOOT_INSTALL,
    BOOT_UEFI_INSTALL,
    BOOT_UEFI_DISK,
    BOOT_UEFI_NVME_INSTALL,
    BOOT_DIAG_LIVE,
    BOOT_DIAG_PANIC,
};

typedef struct boot_fb {
    uint64_t addr;
    uint32_t pitch, width, height;
    uint8_t bpp, red, green, blue;
} boot_fb_t;

extern const uint8_t opertur_diag_build;
const boot_fb_t* boot_info_framebuffer(void);
err_t boot_info_parse(uint64_t address);
int boot_info_has_mmap(void);
int boot_info_is_efi(void);
int boot_info_native_secure(void);
int boot_info_update_trial(void);
const void* boot_info_acpi_rsdp(void);
int boot_info_mmap(hal_mmap_entry_t* out, int max);
int boot_info_range_is_ram(uint64_t start, uint64_t end);
enum boot_mode boot_info_mode(void);
uint64_t boot_info_module_start(void);
uint64_t boot_info_module_end(void);

#endif
