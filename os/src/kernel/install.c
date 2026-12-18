#include "install.h"
#include "boot_info.h"
#include "kernel.h"
#include "block.h"
#include "ata.h"
#include "hal.h"
#include "keyboard.h"
#include "gpt.h"
#include "sfs.h"
#include "journal.h"
#include "kmalloc.h"

#define INSTALL_BATCH 32
#define INSTALL_MAX_SECTORS (64 * 1024 * 1024 / BLOCK_SIZE)
#define SECTORS_MIB (1024U * 1024U / BLOCK_SIZE)
#define UEFI_MIN_SECTORS (48ULL * SECTORS_MIB)
#define UEFI_MAX_SECTORS (32ULL * 1024 * SECTORS_MIB)
#define GPT_TABLE_SECTORS (GPT_MAX_PARTS * sizeof(gpt_entry_t) / BLOCK_SIZE)
#define BITS_PER_SECTOR (BLOCK_SIZE * 8U)

static uint16_t sector_buffer[INSTALL_BATCH * BLOCK_SIZE / sizeof(uint16_t)];

typedef struct {
    uint64_t esp, root, root_end, last_usable, backup_table, capacity;
    sfs_superblock_t seed, target;
    gpt_header_t gpt;
    gpt_mbr_t mbr;
} install_layout_t;

static gpt_entry_t table[GPT_MAX_PARTS];
static uint8_t out_sector[BLOCK_SIZE];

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

static int install_confirm(const char* expected) {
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
    return kstrcmp(line, expected) == 0;
}

static uint32_t ceil_blocks(uint32_t n, uint32_t per_block) {
    return n / per_block + (n % per_block != 0);
}

static uint32_t superblock_checksum(const sfs_superblock_t* sb) {
    uint32_t c = 0;
    for (size_t i = 0; i < sizeof(*sb); i += sizeof(uint32_t)) {
        uint32_t word;
        kmemcpy(&word, (const uint8_t*)sb + i, sizeof(word));
        c ^= word;
    }
    return c;
}

/* The filesystem ends immediately before the backup GPT. The small seed
 * need not reserve metadata for the largest supported destination. */
static int plan_uefi(const uint8_t* image, uint64_t sectors,
                     uint64_t capacity, install_layout_t* l) {
    kmemcpy(&l->mbr, image, BLOCK_SIZE);
    kmemcpy(&l->gpt, image + BLOCK_SIZE, sizeof(l->gpt));
    if (l->mbr.mbr_part[0].type != 0xee || l->gpt.signature != GPT_SIGNATURE ||
        l->gpt.header_size != sizeof(l->gpt) || l->gpt.entry_start_lba != 2 ||
        l->gpt.entry_count != GPT_MAX_PARTS || l->gpt.entry_size != sizeof(gpt_entry_t))
        return 0;
    uint32_t hash = l->gpt.header_crc32;
    l->gpt.header_crc32 = 0;
    if (gpt_crc32(&l->gpt, sizeof(l->gpt)) != hash) return 0;
    kmemcpy(table, image + 2 * BLOCK_SIZE, sizeof(table));
    if (gpt_crc32(table, sizeof(table)) != l->gpt.entry_crc32) return 0;
    l->esp = table[0].start_lba;
    l->root = table[1].start_lba;
    if (l->esp < 2 + GPT_TABLE_SECTORS || table[0].end_lba < l->esp ||
        table[0].end_lba + 1 != l->root || l->root >= sectors ||
        table[1].end_lba < l->root || table[1].end_lba >= sectors)
        return 0;
    kmemcpy(&l->seed, image + l->root * BLOCK_SIZE, sizeof(l->seed));
    if (!SFS_VALID_MAGIC(l->seed.magic) || superblock_checksum(&l->seed) != 0 ||
        l->seed.inode_bmap_start != 1 || l->seed.block_bmap_start != 2 ||
        !l->seed.total_inodes || l->seed.total_inodes > BITS_PER_SECTOR ||
        l->seed.root_inode >= l->seed.total_inodes ||
        l->seed.inode_table_start <= l->seed.block_bmap_start ||
        l->seed.data_start <= l->seed.inode_table_start ||
        l->seed.total_blocks <= l->seed.data_start ||
        l->seed.data_start - l->seed.inode_table_start !=
            ceil_blocks(l->seed.total_inodes, SFS_INODES_PER_BLOCK) ||
        l->seed.inode_table_start - l->seed.block_bmap_start <
            ceil_blocks(l->seed.total_blocks - l->seed.data_start, BITS_PER_SECTOR) ||
        (uint64_t)l->seed.total_blocks + JOURNAL_BLOCKS != table[1].end_lba - l->root + 1)
        return 0;

    l->capacity = capacity;
    l->backup_table = capacity - GPT_TABLE_SECTORS - 1;
    l->last_usable = l->backup_table - 1;
    if (l->last_usable < table[1].end_lba) return 0;
    l->root_end = l->last_usable;
    kmemcpy(&l->target, &l->seed, sizeof(l->target));
    l->target.total_blocks = (uint32_t)(l->root_end - l->root + 1 - JOURNAL_BLOCKS);
    uint32_t bitmap = ceil_blocks(l->target.total_blocks, BITS_PER_SECTOR);
    uint32_t reserved = l->seed.inode_table_start - l->seed.block_bmap_start;
    if (bitmap < reserved) bitmap = reserved;
    l->target.inode_table_start = l->target.block_bmap_start + bitmap;
    /* With 1,024 inodes and ~8 MiB per file, a large volume would run out
     * of inodes long before it ran out of sectors. Use the entire inode map. */
    if (l->target.total_blocks >= 1024U * SECTORS_MIB)
        l->target.total_inodes = BITS_PER_SECTOR;
    l->target.data_start = l->target.inode_table_start +
        ceil_blocks(l->target.total_inodes, SFS_INODES_PER_BLOCK);
    if (l->target.total_blocks < l->target.data_start ||
        l->target.total_blocks - l->target.data_start <
            l->seed.total_blocks - l->seed.data_start)
        return 0;
    l->target.checksum = 0;
    l->target.checksum = superblock_checksum(&l->target);
    return 1;
}

static int zero(const void* bytes, size_t count) {
    const uint8_t* p = bytes;
    while (count >= sizeof(uint64_t)) {
        uint64_t word;
        __builtin_memcpy(&word, p, sizeof(word));
        if (word) return 0;
        p += sizeof(word);
        count -= sizeof(word);
    }
    while (count--) if (*p++) return 0;
    return 1;
}

static int scan_blank(block_dev_t* dev, uint64_t start, uint64_t end) {
    for (uint64_t lba = start; lba < end; ) {
        uint64_t left = end - lba;
        uint8_t n = left > INSTALL_BATCH ? INSTALL_BATCH : (uint8_t)left;
        if (dev->read(dev, lba, n, sector_buffer) != ERR_OK) {
            kputs("[INSTALL] Could not read target. Nothing written.\n");
            return 0;
        }
        if (!zero(sector_buffer, n * BLOCK_SIZE)) {
            kputs("[INSTALL] Refused nonblank disk. Nothing written.\n");
            return 0;
        }
        lba += n;
        if ((lba - start) % (128 * SECTORS_MIB) == 0 && lba < end)
            kprintf("[INSTALL] Scanned %llu of %llu MiB in this region\n",
                    (lba - start) / SECTORS_MIB, (end - start) / SECTORS_MIB);
    }
    return 1;
}

static int checked(block_dev_t* dev, uint64_t lba, uint8_t n, const void* data) {
    return dev->write(dev, lba, n, data) == ERR_OK &&
           dev->read(dev, lba, n, sector_buffer) == ERR_OK &&
           kmemcmp(data, sector_buffer, n * BLOCK_SIZE) == 0;
}

static int copy_sparse(block_dev_t* dev, uint64_t start, uint64_t end, const uint8_t* data) {
    for (uint64_t lba = start; lba < end; ) {
        uint64_t left = end - lba;
        uint8_t n = left > INSTALL_BATCH ? INSTALL_BATCH : (uint8_t)left;
        /* This exact footprint was already read and verified all zero. */
        if (!zero(data, n * BLOCK_SIZE) && !checked(dev, lba, n, data)) return 0;
        lba += n;
        data += n * BLOCK_SIZE;
    }
    return 1;
}

static int put_header(block_dev_t* dev, gpt_header_t header) {
    header.header_crc32 = 0;
    header.header_crc32 = gpt_crc32(&header, sizeof(header));
    kmemset(out_sector, 0, sizeof(out_sector));
    kmemcpy(out_sector, &header, sizeof(header));
    return checked(dev, header.my_lba, 1, out_sector);
}

typedef struct {
    const uint8_t* image;
    uint8_t* copy;
    const sfs_superblock_t* sb;
    uint32_t delta;
} seed_relocation_t;

static uint8_t* seed_copy_block(const seed_relocation_t* r, uint32_t old) {
    return r->copy + (old - r->sb->inode_table_start) * BLOCK_SIZE;
}

static int relocate_block(const seed_relocation_t* r, uint32_t old,
                          unsigned depth, uint32_t* shifted) {
    if (!old) { *shifted = 0; return 1; }
    const sfs_superblock_t* sb = r->sb;
    if (old < sb->data_start || old >= sb->total_blocks) return 0;
    uint32_t bit = old - sb->data_start;
    const uint8_t* allocated = r->image + sb->block_bmap_start * BLOCK_SIZE;
    if (!(allocated[bit / 8] & (1U << (bit % 8)))) return 0;
    *shifted = old + r->delta;
    if (!depth) return 1;
    const uint8_t* src = r->image + old * BLOCK_SIZE;
    uint8_t* out = seed_copy_block(r, old);
    for (uint32_t i = 0; i < SFS_INDIRECT_PTRS; i++) {
        uint32_t child, updated;
        kmemcpy(&child, src + i * sizeof(child), sizeof(child));
        if (!relocate_block(r, child, depth - 1, &updated)) return 0;
        kmemcpy(out + i * sizeof(updated), &updated, sizeof(updated));
    }
    return 1;
}

static int relocate_seed(const seed_relocation_t* r) {
    const sfs_superblock_t* sb = r->sb;
    const uint8_t* imap = r->image + sb->inode_bmap_start * BLOCK_SIZE;
    if (!(imap[sb->root_inode / 8] & (1U << (sb->root_inode % 8)))) return 0;
    for (uint32_t i = 0; i < sb->total_inodes; i++) {
        if (!(imap[i / 8] & (1U << (i % 8)))) continue;
        uint32_t sector = sb->inode_table_start + i / SFS_INODES_PER_BLOCK;
        size_t offset = (i % SFS_INODES_PER_BLOCK) * sizeof(sfs_inode_t);
        sfs_inode_t inode;
        kmemcpy(&inode, r->image + sector * BLOCK_SIZE + offset, sizeof(inode));
        if (inode.type < SFS_TYPE_FILE || inode.type > SFS_TYPE_SYMLINK ||
            (i == sb->root_inode && inode.type != SFS_TYPE_DIR) ||
            (sb->magic == SFS_MAGIC_V1 && inode.triple_indirect) ||
            inode.size > SFS_MAX_BLOCKS(sb->magic) * BLOCK_SIZE) return 0;
        for (unsigned j = 0; j < SFS_DIRECT_BLOCKS; j++) {
            uint32_t updated;
            if (!relocate_block(r, inode.direct[j], 0, &updated)) return 0;
            inode.direct[j] = updated;
        }
        uint32_t indirect, double_indirect, triple_indirect;
        if (!relocate_block(r, inode.indirect, 1, &indirect) ||
            !relocate_block(r, inode.double_indirect, 2, &double_indirect) ||
            !relocate_block(r, inode.triple_indirect, 3, &triple_indirect)) return 0;
        inode.indirect = indirect;
        inode.double_indirect = double_indirect;
        inode.triple_indirect = triple_indirect;
        kmemcpy(seed_copy_block(r, sector) + offset, &inode, sizeof(inode));
    }
    return 1;
}

/* Allocation bits are relative to data_start. Only on-disk pointers need
 * relocation; growing a bitmap must clear the former padding bits. */
static void bitmap_sector(const uint8_t* old, uint32_t nold, uint32_t nnew,
                          uint32_t sector) {
    uint32_t first = sector * BITS_PER_SECTOR;
    kmemset(out_sector, 0, sizeof(out_sector));
    if (first < nold) {
        uint32_t previous = nold - first;
        if (previous > BITS_PER_SECTOR) previous = BITS_PER_SECTOR;
        kmemcpy(out_sector, old + sector * BLOCK_SIZE, (previous + 7) / 8);
        if (previous % 8) out_sector[previous / 8] &= (1U << (previous % 8)) - 1;
    }
    uint32_t valid = first < nnew ? nnew - first : 0;
    if (valid < BITS_PER_SECTOR) {
        if (valid % 8) out_sector[valid / 8] |= 0xffU << (valid % 8);
        uint32_t start = (valid + 7) / 8;
        kmemset(out_sector + start, 0xff, BLOCK_SIZE - start);
    }
}

static int write_seed(block_dev_t* dev, const uint8_t* image, const install_layout_t* l) {
    const uint8_t* seed = image + l->root * BLOCK_SIZE;
    const uint32_t blocks = l->target.total_blocks;
    const uint32_t old_tables = l->seed.data_start - l->seed.inode_table_start;
    const uint32_t old_data = l->seed.total_blocks - l->seed.data_start;
    const uint32_t old_bytes = (old_tables + old_data) * BLOCK_SIZE;
    const uint32_t shift = l->target.data_start - l->seed.data_start;
    const uint8_t* source = seed + l->seed.inode_table_start * BLOCK_SIZE;
    uint8_t* copy = NULL;
    if (shift) {
        copy = kmalloc(old_bytes);
        if (!copy) return 0;
        kmemcpy(copy, source, old_bytes);
        seed_relocation_t transform = { .image = seed, .copy = copy, .sb = &l->seed,
                                        .delta = shift };
        if (!relocate_seed(&transform)) { kfree(copy); return 0; }
        source = copy;
    }
    /* No device write occurs until relocation (where needed) has succeeded. */
    int ok = copy_sparse(dev, l->esp, l->root, image + l->esp * BLOCK_SIZE) &&
        copy_sparse(dev, l->root + l->target.inode_table_start,
                    l->root + l->target.inode_table_start + old_tables, source) &&
        copy_sparse(dev, l->root + l->target.data_start,
                    l->root + l->target.data_start + old_data, source + old_tables * BLOCK_SIZE);
    if (copy) kfree(copy);
    if (!ok) return 0;
    bitmap_sector(seed + l->seed.inode_bmap_start * BLOCK_SIZE,
                  l->seed.total_inodes, l->target.total_inodes, 0);
    if (!checked(dev, l->root + l->target.inode_bmap_start, 1, out_sector)) return 0;
    for (uint32_t i = 0; i < l->target.inode_table_start - l->target.block_bmap_start; i++) {
        bitmap_sector(seed + l->seed.block_bmap_start * BLOCK_SIZE, old_data,
                      blocks - l->target.data_start, i);
        if (!zero(out_sector, BLOCK_SIZE) &&
            !checked(dev, l->root + l->target.block_bmap_start + i, 1, out_sector))
            return 0;
    }
    return checked(dev, l->root + blocks, 1, seed + l->seed.total_blocks * BLOCK_SIZE) &&
           checked(dev, l->root, 1, &l->target);
}

static int write_sized(block_dev_t* dev, const uint8_t* image, install_layout_t* l) {
    if (!write_seed(dev, image, l)) return 0;
    table[1].end_lba = l->root_end;
    l->gpt.last_usable_lba = l->last_usable;
    l->gpt.alternate_lba = l->capacity - 1;
    l->gpt.entry_crc32 = gpt_crc32(table, sizeof(table));
    if (!checked(dev, 2, GPT_TABLE_SECTORS, table) ||
        !checked(dev, l->backup_table, GPT_TABLE_SECTORS, table))
        return 0;
    gpt_header_t backup = l->gpt;
    backup.my_lba = l->capacity - 1;
    backup.alternate_lba = 1;
    backup.entry_start_lba = l->backup_table;
    if (!put_header(dev, backup) || !put_header(dev, l->gpt)) return 0;

    l->mbr.mbr_part[0].sector_count = (uint32_t)(l->capacity - 1);
    return checked(dev, 0, 1, &l->mbr);
}

void install_run(void) {
    const uint8_t* image = (const uint8_t*)boot_info_module_start();
    uint64_t bytes = boot_info_module_end() - boot_info_module_start();
    uint64_t sectors = bytes / BLOCK_SIZE;
    enum boot_mode mode = boot_info_mode();
    int nvme = mode == BOOT_UEFI_NVME_INSTALL;
    int efi = mode == BOOT_UEFI_INSTALL || nvme;
    const char* target = nvme ? "nvme0" : "ata0";
    block_dev_t* dev = block_find(target);

    if (nvme) kputs("\nOPERtur UEFI NVMe Installer (QEMU TCG only)\n"
                    "Virtual NVMe disk: 48 MiB to 32 GiB, serial opertur-install. Escape cancels.\n");
    else if (efi) kputs("\nOPERtur UEFI Installer (QEMU only)\n"
                   "Virtual IDE disk (ata0): 48 MiB to 32 GiB. Escape cancels.\n");
    else kputs("\nOPERtur BIOS Installer\n"
          "Writes a bootable OPERtur image to the first blank ATA disk.\n"
          "Existing partitions and data must be absent. Escape cancels.\n");
    install_layout_t layout;
    int valid = sectors && bytes % BLOCK_SIZE == 0 && sectors <= INSTALL_MAX_SECTORS &&
        image[510] == 0x55 && image[511] == 0xaa && dev &&
        dev->block_size == BLOCK_SIZE && dev->read && dev->write;
    int sized = valid && efi;
    if (!valid ||
        (!efi && (dev->block_count < sectors || dev->block_count > INSTALL_MAX_SECTORS)) ||
        (efi && (sectors != INSTALL_MAX_SECTORS ||
                 image[450] != 0xee || kmemcmp(image + BLOCK_SIZE, "EFI PART", 8) != 0 ||
                 dev->block_count < UEFI_MIN_SECTORS || dev->block_count > UEFI_MAX_SECTORS ||
                 (!nvme && kstrcmp(ata_drive_model(0), "QEMU HARDDISK") != 0))) ||
        (sized && !plan_uefi(image, sectors, dev->block_count, &layout))) {
        kputs("[INSTALL] No supported blank-size target or invalid image. Nothing written.\n");
        return;
    }

    if (efi) {
        for (int i = 0; i < block_count(); i++) {
            block_dev_t* other = block_get(i);
            if (other != dev && other->block_count && kstrcmp(other->name, "ramdisk") != 0) {
                kputs("[INSTALL] Refused another detected disk. Nothing written.\n");
                return;
            }
        }
        if (nvme) kputs("[INSTALL] NVMe target serial: opertur-install, namespace 1.\n");
    }
    kprintf("[INSTALL] Target %s: %llu sectors. Image: %llu sectors.\n",
            target, dev->block_count, sectors);
    if (sized)
        kprintf("[INSTALL] Planned SFS root: %llu MiB. All remaining GPT space goes to SFS.\n",
                (layout.root_end - layout.root + 1) / SECTORS_MIB);
    const char* confirmation = nvme ? "INSTALL UEFI nvme0" :
                               efi ? "INSTALL UEFI ata0" : "INSTALL ata0";
    kprintf("[INSTALL] Type exactly %s and press Enter: ", confirmation);
    if (!install_confirm(confirmation)) {
        kputs("[INSTALL] Cancelled. Nothing written.\n");
        return;
    }

    if (sized) {
        kputs("[INSTALL] Checking the entire disk for existing data before writing...\n");
        if (!scan_blank(dev, 0, layout.capacity)) return;
        kputs("[INSTALL] Writing and verifying resized GPT and SFS...\n");
        if (!write_sized(dev, image, &layout)) {
            kputs("[INSTALL] Resized installation incomplete. Do not boot this target.\n");
            return;
        }
        goto installed;
    }

    kputs("[INSTALL] Scanning the entire target for nonzero data...\n");
    if (!scan_blank(dev, 0, dev->block_count)) return;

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
installed:
    kprintf("[INSTALL] Installation complete. Power off, remove the ISO, and boot the %s disk.\n",
            nvme ? "NVMe" : "ATA");
    for (;;) asm volatile("cli; hlt");
}
