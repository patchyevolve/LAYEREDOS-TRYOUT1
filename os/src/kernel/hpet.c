#include "hpet.h"
#include "acpi.h"
#include "hal.h"
#include "pmm.h"
#include "vmm.h"
#include "kernel.h"

int hpet_present = 0;
int hpet_is_64bit = 0;
uint64_t hpet_hz = 0;
static volatile uint64_t* hpet_regs = NULL;
static uint64_t hpet_period_fs = 0; /* period in femtoseconds */

/* Map a physical address into the kernel's virtual address space */
#define HPET_VADDR 0xFFFFFF1000002000ULL

static volatile uint64_t* hpet_map_mmio(uint64_t phys) {
    uint64_t flags = PAGE_PRESENT | PAGE_WRITE | PAGE_NX | (1ULL << 3) | (1ULL << 4);
    if (vmm_map_page(vmm_get_kernel_pml4(), HPET_VADDR, phys, flags) != ERR_OK)
        return NULL;
    return (volatile uint64_t*)HPET_VADDR;
}

static inline uint64_t hpet_read(unsigned off) {
    return hpet_regs[off / 8];
}

static inline void hpet_write(unsigned off, uint64_t val) {
    hpet_regs[off / 8] = val;
}

static inline uint32_t hpet_read32(unsigned off) {
    return *(volatile uint32_t*)((uintptr_t)hpet_regs + off);
}

err_t hpet_init(void) {
    uint64_t address = acpi_hpet_address();
    if (!address) return ERR_NOENT;
    hpet_regs = hpet_map_mmio(address);
    if (!hpet_regs) return ERR_FAULT;

    uint64_t cap = hpet_read(HPET_GEN_CAP);
    uint64_t period = HPET_CAP_GET_PERIOD(cap);
    /* A 32-bit counter needs wrap extension before it can be monotonic. */
    if (cap == ~0ULL || !(cap & HPET_CAP_WIDTH) || !period || period > 100000000ULL)
        goto unavailable;

    uint64_t conf = hpet_read(HPET_GEN_CONF);
    hpet_write(HPET_GEN_CONF, conf & ~(HPET_CONF_ENABLE | HPET_CONF_LEG_RT));
    unsigned timers = ((cap & HPET_CAP_NUM_TIMERS) >> 8) + 1;
    for (unsigned n = 0; n < timers; ++n) {
        unsigned offset = HPET_T0_CONF + 0x20 * n;
        /* Own the main counter only. No timer comparator may inject IRQs. */
        hpet_write(offset, hpet_read(offset) & ~((1ULL << 2) | (1ULL << 14)));
    }
    hpet_write(HPET_MAIN_CNT, 0);
    hpet_write(HPET_GEN_CONF, (conf & ~HPET_CONF_LEG_RT) | HPET_CONF_ENABLE);
    uint64_t start = hpet_read(HPET_MAIN_CNT);
    for (unsigned polls = 0; polls < 100000; ++polls) {
        if (hpet_read(HPET_MAIN_CNT) > start) {
            hpet_is_64bit = 1;
            hpet_period_fs = period;
            hpet_hz = 1000000000000000ULL / period;
            hpet_present = 1;
            kprintf("[HPET] ACPI MMIO %llx: 64-bit counter advancing at %llu Hz; interrupt routes unchanged\n",
                    address, hpet_hz);
            return ERR_OK;
        }
        asm volatile("pause");
    }
    hpet_write(HPET_GEN_CONF, conf & ~(HPET_CONF_ENABLE | HPET_CONF_LEG_RT));
unavailable:
    vmm_unmap_page(vmm_get_kernel_pml4(), HPET_VADDR);
    hpet_regs = NULL;
    return ERR_IO;
}

void hpet_enable(void) {
    if (!hpet_present) return;
    uint64_t conf = hpet_read(HPET_GEN_CONF);
    conf |= HPET_CONF_ENABLE;
    hpet_write(HPET_GEN_CONF, conf);
}

void hpet_disable(void) {
    if (!hpet_present) return;
    uint64_t conf = hpet_read(HPET_GEN_CONF);
    conf &= ~HPET_CONF_ENABLE;
    hpet_write(HPET_GEN_CONF, conf);
}

uint64_t hpet_read_counter(void) {
    if (!hpet_present) return 0;
    if (hpet_is_64bit) {
        uint32_t hi_1, lo, hi_2;
        do {
            hi_1 = hpet_read32(HPET_MAIN_CNT + 4);
            lo    = hpet_read32(HPET_MAIN_CNT);
            hi_2 = hpet_read32(HPET_MAIN_CNT + 4);
        } while (hi_1 != hi_2);
        return ((uint64_t)hi_1 << 32) | lo;
    }
    return hpet_read32(HPET_MAIN_CNT);
}

uint64_t hpet_ns(void) {
    if (!hpet_present || hpet_period_fs == 0) return 0;
    /* Convert counter to nanoseconds */
    uint64_t count = hpet_read_counter();
    /* count * period_fs / 1e6 = nanoseconds
     * Use 128-bit intermediate: (count * period_fs) / 1000000
     * But to avoid overflow, do in parts */
    __uint128_t ns = (__uint128_t)count * hpet_period_fs / 1000000ULL;
    return (uint64_t)ns;
}

/* Older boot callers split probe and activation. The probe has confirmed
 * the counter runs; this is idempotent and never enables comparator IRQs. */
void hpet_timer_init(void) {
    hpet_enable();
}
