#include "kernel.h"
#include "block.h"
#include "boot_info.h"
#include "boot_update.h"
#include "opertur_update_state.h"
#include "opertur_version.h"
#include "sha256.h"
#include "opertur_os_verifier.h"

static int mount_ready, promoted, staging;

const uint8_t* boot_update_client(const char* path, size_t* size) {
#if OPERTUR_OS_VERIFIER_ENABLED
    extern const uint8_t opertur_os_verifier_begin[], opertur_os_verifier_end[];
    /* The signed kernel and its root updater always roll forward or back
     * together. A mutable data-volume ELF never obtains this capability. */
    if (mount_ready && boot_info_native_secure() && boot_info_mode()==BOOT_UEFI_DISK &&
        !kstrcmp(path,"/os-update.elf")) {
        *size=(uintptr_t)opertur_os_verifier_end-(uintptr_t)opertur_os_verifier_begin;
        return opertur_os_verifier_begin;
    }
#else
    (void)path; (void)size;
#endif
    return NULL;
}

void boot_update_root_ready(void) { mount_ready = 1; }

/* The host updater is excluded while the VM is running. The raw
 * selector and slots have no filesystem/cache clients; NVMe writes
 * below are synchronous and use Force Unit Access. */
int boot_update_confirm(void) {
    int slot = boot_info_update_trial();
    if (slot < 0 || __atomic_load_n(&promoted, __ATOMIC_ACQUIRE)) return ERR_OK;
    if (!mount_ready || !boot_info_native_secure()) return ERR_PERM;
    block_dev_t* esp = block_find("nvme0p1");
    if (!esp || !esp->read || !esp->write || esp->block_size != OP_UP_SECTOR ||
        esp->block_count != OP_UP_ESP_SECTORS) return ERR_INVAL;
    op_update_state a, b;
    if (esp->read(esp, OP_UP_META_0, 1, &a) != ERR_OK) a.magic = 0;
    if (esp->read(esp, OP_UP_META_1, 1, &b) != ERR_OK) b.magic = 0;
    const op_update_state* s = op_update_latest(&a, &b);
    if (!s || s->phase != OP_UP_ATTEMPTED || s->active == (unsigned)slot ||
        s->generation >= ~0ULL-1) return ERR_INVAL;
    uint64_t target = s == &a ? OP_UP_META_1 : OP_UP_META_0;
    op_update_state next;
    kmemcpy(&next,s,sizeof(next));
    next.active = (unsigned)slot;
    next.phase = OP_UP_STABLE;
    next.generation++;
    next.crc = op_update_crc(&next);
    if (esp->write(esp, target, 1, &next) != ERR_OK ||
        esp->read(esp, target, 1, &a) != ERR_OK ||
        kmemcmp(&next,&a,sizeof(a))) return ERR_IO;
    __atomic_store_n(&promoted, 1, __ATOMIC_RELEASE);
    kputs("[UPDATE] Native PID 1 confirmed trial; new slot active.\n");
    return ERR_OK;
}

static int stage_locked(const uint8_t* image, size_t size, uint64_t release,
                        const uint8_t expected_digest[32]) {
    if (!mount_ready || !boot_info_native_secure() || boot_info_mode() != BOOT_UEFI_DISK)
        return ERR_PERM;
    if (boot_info_update_trial() >= 0 && !__atomic_load_n(&promoted, __ATOMIC_ACQUIRE))
        return ERR_BUSY;
    if (size < OP_UP_SECTOR || size > OP_UP_SLOT_MAX ||
        release <= OPERTUR_RELEASE_SEQUENCE || release == ~0ULL)
        return ERR_INVAL;
    block_dev_t* esp = block_find("nvme0p1");
    if (!esp || !esp->read || !esp->write || esp->block_size != OP_UP_SECTOR ||
        esp->block_count != OP_UP_ESP_SECTORS)
        return ERR_INVAL;
    op_update_state a, b;
    if (esp->read(esp, OP_UP_META_0, 1, &a) != ERR_OK ||
        esp->read(esp, OP_UP_META_1, 1, &b) != ERR_OK)
        return ERR_IO;
    const op_update_state* s = op_update_latest(&a, &b);
    if (!s || s->generation >= ~0ULL-2 || release <= s->last_guest_release)
        return ERR_INVAL;
    if (s->phase != OP_UP_STABLE) return ERR_BUSY;

    unsigned slot = 1 - s->active;
    uint64_t lba = slot ? OP_UP_SLOT_B : OP_UP_SLOT_A;
    uint8_t buf[4096], digest[32];
    sha256_ctx_t sha;
    /* Verify the user-supplied complete image before touching the slot.
     * Re-hash its durable readback too: another user thread could mutate
     * memory between verification and the second copy_from_user pass. */
    sha256_init(&sha);
    for (size_t i = 0; i < size; ) {
        size_t n = size - i < sizeof(buf) ? size - i : sizeof(buf);
        if (copy_from_user(buf, image + i, n) != ERR_OK) return ERR_FAULT;
        if (!i && (buf[0] != 'M' || buf[1] != 'Z')) return ERR_INVAL;
        sha256_update(&sha, buf, n);
        i += n;
    }
    sha256_final(&sha, digest);
    if (kmemcmp(digest, expected_digest, 32)) return ERR_INVAL;

    kprintf("[UPDATE] Writing inactive slot %c (%lu bytes)\n", 'A' + slot, size);
    for (size_t i = 0; i < size; ) {
        size_t n = size - i < sizeof(buf) ? size - i : sizeof(buf);
        unsigned sectors = (n + OP_UP_SECTOR - 1) / OP_UP_SECTOR;
        if (copy_from_user(buf, image + i, n) != ERR_OK) return ERR_FAULT;
        kmemset(buf + n, 0, sectors * OP_UP_SECTOR - n);
        if (esp->write(esp, lba + i / OP_UP_SECTOR, sectors, buf) != ERR_OK)
            return ERR_IO;
        i += n;
    }
    sha256_init(&sha);
    for (size_t i = 0; i < size; ) {
        size_t n = size - i < sizeof(buf) ? size - i : sizeof(buf);
        if (esp->read(esp, lba + i / OP_UP_SECTOR,
                      (n + OP_UP_SECTOR - 1) / OP_UP_SECTOR, buf) != ERR_OK)
            return ERR_IO;
        sha256_update(&sha, buf, n);
        i += n;
    }
    sha256_final(&sha, digest);
    if (kmemcmp(digest, expected_digest, 32)) return ERR_IO;

    op_update_state next;
    kmemcpy(&next, s, sizeof(next));
    next.generation++;
    next.size[slot] = size;
    next.phase = OP_UP_ARMED;
    next.last_guest_release = release;
    next.crc = op_update_crc(&next);
    uint64_t target = s == &a ? OP_UP_META_1 : OP_UP_META_0;
    if (esp->write(esp, target, 1, &next) != ERR_OK ||
        esp->read(esp, target, 1, &a) != ERR_OK ||
        kmemcmp(&next, &a, sizeof(a)))
        return ERR_IO;
    return ERR_OK;
}

int boot_update_stage(const uint8_t* image, size_t size,
                      uint64_t release, const uint8_t expected_digest[32]) {
    if (__atomic_exchange_n(&staging, 1, __ATOMIC_ACQUIRE)) return ERR_BUSY;
    int error = stage_locked(image, size, release, expected_digest);
    __atomic_store_n(&staging, 0, __ATOMIC_RELEASE);
    return error;
}
