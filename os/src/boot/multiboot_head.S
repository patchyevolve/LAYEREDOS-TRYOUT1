.section .multiboot, "a", @progbits
.align 8
multiboot_header_start:
.long 0xE85250D6              /* multiboot2 magic */
.long 0                        /* architecture: 0 = i386 */
.long multiboot_header_end - multiboot_header_start  /* header length */
.long -(0xE85250D6 + 0 + (multiboot_header_end - multiboot_header_start))  /* checksum */

#if defined(OPERTUR_DIAG_BOOT) || defined(OPERTUR_UEFI_FB)
/* Request optional RGB graphics for EFI; keep the BIOS kernel in text mode. */
.word 5
.word 1
.long 20
.long 1024, 768, 32
.balign 8
#endif

/* End tag (required) */
.word 0    /* type = 0 */
.word 0    /* flags */
.long 8    /* size */
multiboot_header_end:

.section .rodata, "a", @progbits
.global opertur_diag_build
opertur_diag_build:
#ifdef OPERTUR_DIAG_BOOT
.byte 1
#else
.byte 0
#endif
