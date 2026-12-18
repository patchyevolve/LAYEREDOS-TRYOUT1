#ifndef OPERTUR_BOOT_LIMITS_H
#define OPERTUR_BOOT_LIMITS_H
/* One 1 GiB page-directory at the upper kernel alias. The EFI producer,
 * handoff parser and assembly bridge must describe the same window. */
#define OPERTUR_BOOT_PDE_COUNT 512
#define OPERTUR_BOOT_PDE_BYTES 0x200000
#ifndef __ASSEMBLER__
#define OPERTUR_BOOT_DIRECT_LIMIT (OPERTUR_BOOT_PDE_COUNT * 1ULL * OPERTUR_BOOT_PDE_BYTES)
#endif
#endif
