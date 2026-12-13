#ifndef BOOT_INFO_H
#define BOOT_INFO_H

#include "types.h"
#include "hal.h"

#define MULTIBOOT2_MAGIC 0x36D76289UL
#define BOOT_IDENTITY_LIMIT (512ULL * 1024 * 1024)

enum boot_mode {
    BOOT_NORMAL,
    BOOT_LIVE,
    BOOT_INSTALL,
};

err_t boot_info_parse(uint64_t address);
int boot_info_has_mmap(void);
int boot_info_mmap(hal_mmap_entry_t* out, int max);
int boot_info_range_is_ram(uint64_t start, uint64_t end);
enum boot_mode boot_info_mode(void);
uint64_t boot_info_module_start(void);
uint64_t boot_info_module_end(void);

#endif
