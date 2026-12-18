/* The UEFI x64 ABI subsets used by the freestanding diagnostics loader.
 * Function indices and layouts are from the UEFI System Table specification. */
#ifndef DIAG_EFI_H
#define DIAG_EFI_H
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef __SIZE_TYPE__ usize;
typedef usize efi_status;
typedef void* handle;
typedef struct { u32 a; u16 b, c; u8 d[8]; } guid_t;
typedef struct { guid_t id; void* table; } cfg_t;
typedef struct { u64 signature; u32 revision, size, crc32, reserved; } header_t;
typedef struct { header_t hdr; void* fn[44]; } services_t;
typedef struct { void* reset; efi_status (*print)(void*, const u16*); } output_t;
typedef struct {
    header_t hdr;
    u16* vendor; u32 revision;
    handle input_handle; void* input;
    handle output_handle; output_t* output;
    handle error_handle; void* error;
    services_t* runtime; services_t* boot;
    usize count; cfg_t* config;
} system_t;
typedef struct { u32 type, pad; u64 start, virtual_addr, pages, attrs; } desc_t;
typedef struct { u32 version, width, height, format, masks[4], stride; } gop_info_t;
typedef struct {
    u32 max_mode, mode;
    gop_info_t* info;
    usize info_size;
    u64 base;
    usize bytes;
} gop_mode_t;
typedef struct { void* query; void* set; void* blt; gop_mode_t* mode; } gop_t;

#define GET_VAR(st) ((efi_status (*)(const u16*, const guid_t*, u32*, usize*, void*))(st)->runtime->fn[6])
#define ALLOC_PAGES(st) ((efi_status (*)(u32,u32,usize,u64*))(st)->boot->fn[2])
#define MEMORY_MAP(st) ((efi_status (*)(usize*,void*,usize*,usize*,u32*))(st)->boot->fn[4])
#define EXIT_BOOT(st) ((efi_status (*)(handle,usize))(st)->boot->fn[26])
#define LOCATE_PROTOCOL(st) ((efi_status (*)(const guid_t*,void*,void**))(st)->boot->fn[37])
#define ERR(n) (0x8000000000000000ULL | (n))
#endif
