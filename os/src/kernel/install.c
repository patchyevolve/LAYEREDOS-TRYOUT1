#include "install.h"
#include "boot_info.h"
#include "kernel.h"
#include "block.h"
#include "hal.h"
#include "keyboard.h"

#define INSTALL_BATCH 16
#define INSTALL_MAX_SECTORS (64 * 1024 * 1024 / BLOCK_SIZE)
static uint16_t sector_buffer[INSTALL_BATCH * BLOCK_SIZE / sizeof(uint16_t)];

static int install_getchar(void) {
    for (;;) {
        if (hal_uart_data_available()) return (unsigned char)hal_uart_getchar();
        /* Poll the legacy controller while the early installer owns input.
         * GRUB can leave PS/2 IRQ delivery disabled; feed pending keyboard
         * bytes through the same decoder with interrupts masked. */
        cpu_flags_t flags = hal_save_irq();
        if ((inb(0x64) & 0x21) == 0x01) keyboard_irq_handler(NULL, NULL);
        hal_restore_irq(flags);
        if (keyboard_data_available()) return keyboard_getchar();
        asm volatile("sti; hlt");
    }
}

static int install_confirm(void) {
    char line[24];
    size_t n = 0;
    for (;;) {
        int c = install_getchar();
        if (c == 27) { kputs("\n"); return 0; }
        if (c == '\r' || c == '\n') break;
        if (c == '\b' || c == 127) {
            if (n) { n--; kputs("\b \b"); }
            continue;
        }
        if (c >= 32 && c <= 126) {
            if (n == sizeof(line) - 1) { kputs("\n"); return 0; }
            line[n++] = (char)c;
            kputchar((char)c);
        }
    }
    line[n] = 0;
    kputs("\n");
    return kstrcmp(line, "INSTALL ata0") == 0;
}

void install_run(void) {
    const uint8_t* image = (const uint8_t*)boot_info_module_start();
    uint64_t bytes = boot_info_module_end() - boot_info_module_start();
    uint64_t sectors = bytes / BLOCK_SIZE;
    block_dev_t* dev = block_find("ata0");

    kputs("\nOPERtur BIOS Installer\n"
          "Writes a bootable OPERtur image to the first blank ATA disk.\n"
          "Existing partitions and data must be absent. Escape cancels.\n");
    if (!sectors || bytes % BLOCK_SIZE || sectors > INSTALL_MAX_SECTORS ||
        image[510] != 0x55 || image[511] != 0xAA ||
        !dev || dev->block_size != BLOCK_SIZE || !dev->read || !dev->write ||
        dev->block_count < sectors || dev->block_count > INSTALL_MAX_SECTORS) {
        kputs("[INSTALL] No supported blank-size target or invalid image. Nothing written.\n");
        return;
    }

    kprintf("[INSTALL] Target ata0: %llu sectors. Image: %llu sectors.\n",
            dev->block_count, sectors);
    kputs("[INSTALL] Type exactly INSTALL ata0 and press Enter: ");
    if (!install_confirm()) {
        kputs("[INSTALL] Cancelled. Nothing written.\n");
        return;
    }

    /* Do not infer blankness from a missing partition signature. Check
     * every sector, including the area beyond the installation image. */
    kputs("[INSTALL] Scanning the entire target for nonzero data...\n");
    for (uint64_t lba = 0; lba < dev->block_count; ) {
        uint64_t left = dev->block_count - lba;
        uint8_t n = left > INSTALL_BATCH ? INSTALL_BATCH : (uint8_t)left;
        if (dev->read(dev, lba, n, sector_buffer) != ERR_OK) {
            kputs("[INSTALL] Could not read target. Nothing written.\n");
            return;
        }
        for (unsigned i = 0; i < n * BLOCK_SIZE / sizeof(uint16_t); i++) {
            if (sector_buffer[i]) {
                kputs("[INSTALL] Refused nonblank disk. Nothing written.\n");
                return;
            }
        }
        lba += n;
    }

    kputs("[INSTALL] Writing and verifying disk image...\n");
    /* Leave LBA 0 blank until every payload sector has been verified. */
    for (uint64_t lba = 1; lba < sectors; ) {
        uint64_t left = sectors - lba;
        uint8_t n = left > INSTALL_BATCH ? INSTALL_BATCH : (uint8_t)left;
        const uint8_t* data = image + lba * BLOCK_SIZE;
        if (dev->write(dev, lba, n, data) != ERR_OK ||
            dev->read(dev, lba, n, sector_buffer) != ERR_OK ||
            kmemcmp(data, sector_buffer, n * BLOCK_SIZE) != 0) {
            kputs("[INSTALL] Installation incomplete. The boot sector was not written.\n");
            return;
        }
        lba += n;
    }
    if (dev->write(dev, 0, 1, image) != ERR_OK ||
        dev->read(dev, 0, 1, sector_buffer) != ERR_OK ||
        kmemcmp(image, sector_buffer, BLOCK_SIZE) != 0) {
        kputs("[INSTALL] Boot sector verification failed. Do not boot this target.\n");
        return;
    }
    kputs("[INSTALL] Installation complete. Power off, remove the ISO, and boot the ATA disk.\n");
    for (;;) asm volatile("cli; hlt");
}
