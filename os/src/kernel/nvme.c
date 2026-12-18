#include "kernel.h"
#include "nvme.h"
#include "pci.h"
#include "vmm.h"
#include "block.h"
#include "hal.h"
#include "hpet.h"
#include "sync.h"

#define MMIO_VA 0xFFFFFFC000000000ULL
#define DOORBELL 0x1000
#define CAP   0x00
#define VS    0x08
#define INTMS 0x0c
#define CC    0x14
#define CSTS  0x1c
#define AQA   0x24
#define ASQ   0x28
#define ACQ   0x30
#define RDY   1U
#define CFS   2U
#define DEPTH_LIMIT 64U
#define NSID 1U

typedef struct {
    uint32_t cdw0, nsid;
    uint64_t reserved, mptr, prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
} command_t;

typedef struct {
    uint32_t dw0, dw1;
    /* DW2 and DW3: SQ head, SQ ID, CID, status+phase, low to high. */
    uint64_t tail_words;
} completion_t;

_Static_assert(sizeof(command_t) == 64 && sizeof(completion_t) == 16,
               "NVMe queue entry layout");
_Static_assert(offsetof(completion_t, tail_words) == 8, "NVMe completion tail alignment");
#define DMA_PAGE __attribute__((aligned(PAGE_SIZE)))
/* Permanent DMA pages: a late completion after timeout cannot touch
 * memory handed back to another subsystem. */
static command_t asq[DEPTH_LIMIT] DMA_PAGE, iosq[DEPTH_LIMIT] DMA_PAGE;
static completion_t acq[DEPTH_LIMIT] DMA_PAGE, iocq[DEPTH_LIMIT] DMA_PAGE;
static uint8_t bounce[PAGE_SIZE] DMA_PAGE;
typedef struct {
    command_t* sq;
    volatile completion_t* cq;
    unsigned id, head, tail, phase;
} queue_t;

static queue_t admin = { .sq = asq, .cq = acq, .phase = 1 };
static queue_t io = { .sq = iosq, .cq = iocq, .id = 1, .phase = 1 };
static volatile uint32_t* regs;
static unsigned depth;
static uint16_t cid;
static int failed, read_timeout;
static unsigned ready_timeout;
static unsigned tcg_late_completions;
static spinlock_t lock;
static err_t setup_controller(int install, uint64_t* sectors_out);

static uint32_t rd(unsigned offset) { return regs[offset / 4]; }
static void wr(unsigned offset, uint32_t val) { regs[offset / 4] = val; }
static void wr64(unsigned offset, uint64_t val) {
    wr(offset, (uint32_t)val);
    wr(offset + 4, (uint32_t)(val >> 32));
}

static int timed_out(uint64_t* start, uint32_t ms) {
    /* IRQs can be masked. A backwards TSC sample must not underflow and
     * masquerade as an elapsed multi-second deadline on a VM. */
    uint64_t now = rdtsc();
    if (now < *start) { *start = now; return 0; }
    return now - *start >= (tsc_khz ? tsc_khz : 4000000ULL) * ms;
}

static int wait_ready(int ready, unsigned ms) {
    uint64_t start = rdtsc();
    do {
        uint32_t status = rd(CSTS);
        if (status == 0xffffffffU || (ready && (status & CFS))) return -1;
        if (!!(status & RDY) == ready) return 0;
        hal_udelay(10);
    } while (!timed_out(&start, ms));
    return -1;
}

/* One outstanding command per ring, with normal SQ tail/CQ head wrap. */
static err_t submit(queue_t* q, command_t cmd) {
    read_timeout = 0;
    if (failed) return ERR_IO;
    uint16_t expected = cid++;
    cmd.cdw0 |= (uint32_t)expected << 16;
    unsigned submitted = q->tail;
    q->sq[submitted] = cmd;
    q->tail = (q->tail + 1) % depth;
    asm volatile("sfence" ::: "memory");
    wr(DOORBELL + 8 * q->id, q->tail);
    volatile const completion_t* slot = &q->cq[q->head];
    uint64_t start = rdtsc(), first_tsc = start;
    uint32_t controller = rd(CSTS);
    uint16_t status, seen_cid, seen_sq, seen_sq_head;
    unsigned polls = 0, last_hpet_progress = 0;
    int tcg = hal_is_qemu_tcg(), hpet_wait = tcg && hpet_present;
    int clock_started = 0, jump_rebased = 0;
    uint64_t first_hpet = 0, last_hpet = 0, elapsed_ns = 0;
    for (;;) {
        /* Fast completions need no extra device-timer reads. On TCG the
         * guest TSC may jump while little queue polling actually occurs.
         * For slow paths use the independent HPET device clock, and
         * periodically refresh it rather than doing MMIO on every poll. */
        int tsc_expired = timed_out(&start, 5000);
        if (hpet_wait && polls >= 128 && (polls & 127U) == 0) {
            uint64_t now = hpet_ns();
            if (!clock_started || now < last_hpet) {
                first_hpet = now;
                elapsed_ns = 0;
                clock_started = 1;
                last_hpet_progress = polls;
            } else if (now != last_hpet) {
                last_hpet_progress = polls;
                /* A long vCPU pause can span the timer budget before the
                 * guest can observe CQ progress. Grant observation time
                 * once after such a jump, never by reissuing the command. */
                if (!jump_rebased && now - last_hpet > 500000000ULL) {
                    first_hpet = now;
                    jump_rebased = 1;
                }
                elapsed_ns = now - first_hpet;
            }
            last_hpet = now;
        }
        int wall_expired = hpet_wait ? elapsed_ns >= 5000000000ULL : tsc_expired;
        int deadline;
        if (hpet_wait) {
            deadline = (wall_expired && polls >= 4096) ||
                       polls - last_hpet_progress >= 2000000U || polls >= 64000000U;
        } else {
            deadline = polls >= 2000000U ||
                (wall_expired && (!tcg || polls >= 4096));
        }
        if (deadline || (polls & (tcg ? 255U : 15U)) == 0) controller = rd(CSTS);
        int unavailable = controller == 0xffffffffU || (controller & CFS) || !(controller & RDY);
        /* Sample the phase and the identity in one aligned DMA load. Do
         * not consume a slot with the right phase but mismatched identity:
         * it is not a completion we can acknowledge against this command. */
        uint64_t words = __atomic_load_n(&slot->tail_words, __ATOMIC_ACQUIRE);
        status = (uint16_t)(words >> 48);
        seen_cid = (uint16_t)(words >> 32);
        seen_sq = (uint16_t)(words >> 16);
        seen_sq_head = (uint16_t)words;
        if (!unavailable && (status & 1) == q->phase && seen_cid == expected && seen_sq == q->id) {
            q->head = (q->head + 1) % depth;
            if (!q->head) q->phase ^= 1;
            wr(DOORBELL + 8 * q->id + 4, q->head);
            if (tsc_expired && tcg && ++tcg_late_completions <= 3)
                kprintf("[NVMe] Completion observed after TCG wall-time jump\n");
            if (!((status >> 1) & 0x7ffU)) return ERR_OK;
            kprintf("[NVMe] Queue %u command 0x%x failed (status 0x%x)\n",
                    q->id, cmd.cdw0 & 0xff, status);
            return ERR_IO;
        }
        if (unavailable || deadline) break;
        ++polls;
        if (!tcg && tsc_khz) hal_udelay(4);
        else asm volatile("pause");
    }
    failed = 1;
    const char* reason = controller == 0xffffffffU || (controller & CFS) || !(controller & RDY)
        ? "controller not ready/fatal" :
        (status & 1) == q->phase ? "unexpected completion identity" : "completion deadline";
    /* Only a read with no matching completion, and a still-responsive
     * emulated controller, is eligible for bounded retry after reset. */
    read_timeout = tcg && q->id == 1 && (cmd.cdw0 & 0xff) == 2 &&
        controller != 0xffffffffU && !(controller & CFS) && (controller & RDY) &&
        (status & 1) != q->phase;
    kprintf("[NVMe] Queue %u stopped: %s; op=0x%x lba=%llu cid=%u seen=%u "
            "sq=%u status=0x%x phase=%u head=%u tail=%u CSTS=0x%x\n",
            q->id, reason, cmd.cdw0 & 0xff, ((uint64_t)cmd.cdw11 << 32) | cmd.cdw10,
            (unsigned)expected, (unsigned)seen_cid, (unsigned)seen_sq,
            (unsigned)status, q->phase, q->head, q->tail, controller);
    uint64_t end_tsc = rdtsc();
    kprintf("[NVMe] Stop sample: tcg=%u polls=%u elapsed_cycles=%llu tsc_khz=%llu "
            "hpet=%u observed_ms=%llu sqslot=%u sqcid=%u cq_sqhd=%u\n",
            (unsigned)tcg, polls, end_tsc >= first_tsc ? end_tsc - first_tsc : 0,
            tsc_khz, (unsigned)hpet_wait, elapsed_ns / 1000000ULL,
            submitted, (unsigned)(__atomic_load_n(&q->sq[submitted].cdw0,
                                                          __ATOMIC_RELAXED) >> 16),
            (unsigned)seen_sq_head);
    return ERR_IO;
}

static err_t transfer(block_dev_t* dev, uint64_t lba, uint8_t count,
                      void* out, const void* in) {
    if (!count || (!out && !in) || lba >= dev->block_count ||
        count > dev->block_count - lba) return ERR_INVAL;
    for (unsigned done = 0; done < count; ) {
        unsigned n = count - done;
        if (n > PAGE_SIZE / BLOCK_SIZE) n = PAGE_SIZE / BLOCK_SIZE;
        uint64_t sector = lba + done;
        const command_t cmd = {
            .cdw0 = in ? 1 : 2, .nsid = NSID, .prp1 = VIRT_TO_PHYS(bounce),
            .cdw10 = (uint32_t)sector, .cdw11 = (uint32_t)(sector >> 32),
            /* Force Unit Access makes a successful write durable. */
            .cdw12 = (n - 1) | (in ? 1U << 30 : 0),
        };
        cpu_flags_t flags;
        spinlock_acquire(&lock, &flags);
        if (in) kmemcpy(bounce, (const uint8_t*)in + done * BLOCK_SIZE, n * BLOCK_SIZE);
        err_t e = submit(&io, cmd);
        if (e != ERR_OK && out && read_timeout) {
            /* The lock excludes every other transfer. A read is idempotent;
             * never retry a write with an unknown outcome. Wait for the old
             * controller to go not-ready before reusing any DMA buffers. */
            uint64_t sectors = 0;
            kprintf("[NVMe] Resetting stalled QEMU read queue once at LBA %llu\n", sector);
            e = setup_controller(0, &sectors);
            if (e == ERR_OK && sectors == dev->block_count) e = submit(&io, cmd);
            else e = ERR_IO;
            if (e == ERR_OK) kputs("[NVMe] Read recovered after controller reset\n");
            else {
                failed = 1;
                read_timeout = 0;
            }
        }
        if (e == ERR_OK && out)
            kmemcpy((uint8_t*)out + done * BLOCK_SIZE, bounce, n * BLOCK_SIZE);
        spinlock_release(&lock, flags);
        if (e != ERR_OK) return e;
        done += n;
    }
    return ERR_OK;
}

static err_t read_blocks(block_dev_t* dev, uint64_t lba, uint8_t count, void* out) {
    return transfer(dev, lba, count, out, NULL);
}
static err_t write_blocks(block_dev_t* dev, uint64_t lba, uint8_t count, const void* in) {
    return transfer(dev, lba, count, NULL, in);
}

static pci_device_t* find_controller(int single) {
    pci_device_t* match = NULL;
    for (int i = 0; i < pci_device_count(); i++) {
        pci_device_t* dev = pci_get_device(i);
        if (dev && dev->class_code == PCI_CLASS_STORAGE &&
            dev->subclass == PCI_SUBCLASS_NVME && dev->prog_if == 2) {
            if (!single) return dev;
            if (match) {
                kputs("[NVMe] Installer refuses multiple NVMe controllers\n");
                return NULL;
            }
            match = dev;
        }
    }
    return match;
}

static err_t setup_controller(int install, uint64_t* sectors_out) {
    failed = 1;
    read_timeout = 0;
    wr(CC, rd(CC) & ~1U);
    if (wait_ready(0, ready_timeout)) {
        kputs("[NVMe] Controller reset timed out\n");
        return ERR_IO;
    }
    /* Controller is disabled: no DMA can target the now-reset rings. */
    kmemset(asq, 0, sizeof(asq));
    kmemset(acq, 0, sizeof(acq));
    kmemset(iosq, 0, sizeof(iosq));
    kmemset(iocq, 0, sizeof(iocq));
    admin.head = admin.tail = io.head = io.tail = 0;
    admin.phase = io.phase = 1;
    asm volatile("sfence" ::: "memory");
    wr(INTMS, 0xffffffffU);
    wr(AQA, (depth - 1) | ((depth - 1) << 16));
    wr64(ASQ, VIRT_TO_PHYS(asq));
    wr64(ACQ, VIRT_TO_PHYS(acq));
    wr(CC, 1U | (6U << 16) | (4U << 20));
    if (wait_ready(1, ready_timeout)) { kputs("[NVMe] Controller not ready\n"); return ERR_IO; }
    failed = 0;
    if (install) {
        command_t ctrl = { .cdw0 = 0x06, .cdw10 = 1, .prp1 = VIRT_TO_PHYS(bounce) };
        if (submit(&admin, ctrl) != ERR_OK) return ERR_IO;
        /* Identify Controller SN is padded to exactly 20 bytes. Requiring
         * an opt-in serial avoids treating a generic QEMU disk as a target. */
        if (kmemcmp(bounce + 4, "opertur-install     ", 20) != 0) {
            kputs("[NVMe] Installer requires serial opertur-install\n");
            return ERR_PERM;
        }
        command_t list = { .cdw0 = 0x06, .cdw10 = 2, .prp1 = VIRT_TO_PHYS(bounce) };
        if (submit(&admin, list) != ERR_OK) return ERR_IO;
        uint32_t first;
        kmemcpy(&first, bounce, sizeof(first));
        if (first != NSID) return ERR_PERM;
        for (unsigned i = sizeof(first); i < PAGE_SIZE; i++) {
            if (bounce[i]) {
                kputs("[NVMe] Installer refuses multiple active namespaces\n");
                return ERR_PERM;
            }
        }
    }

    command_t identify = { .cdw0 = 0x06, .nsid = NSID, .prp1 = VIRT_TO_PHYS(bounce) };
    if (submit(&admin, identify) != ERR_OK) return ERR_IO;
    uint64_t sectors;
    kmemcpy(&sectors, bounce, sizeof(sectors));
    /* Identify Namespace: FLBAS selects LBAF; LBADS is its third byte. */
    unsigned fmt = (bounce[26] & 0xf) | ((bounce[26] >> 1) & 0x30);
    unsigned off = 128 + 4 * fmt;
    if (!sectors || fmt > bounce[25] || bounce[off] || bounce[off + 1] ||
        bounce[off + 2] != 9 || (bounce[29] & 7)) {
        kputs("[NVMe] NS1 unsupported: need 512-byte sectors without metadata\n");
        return ERR_INVAL;
    }

    /* Request one I/O queue pair, then create physically contiguous CQ1/SQ1. */
    command_t number = { .cdw0 = 0x09, .cdw10 = 0x07 };
    command_t cq = { .cdw0 = 0x05, .prp1 = VIRT_TO_PHYS(iocq),
                     .cdw10 = ((depth - 1) << 16) | 1, .cdw11 = 1 };
    command_t sq = { .cdw0 = 0x01, .prp1 = VIRT_TO_PHYS(iosq),
                     .cdw10 = ((depth - 1) << 16) | 1, .cdw11 = (1U << 16) | 1 };
    if (submit(&admin, number) != ERR_OK || submit(&admin, cq) != ERR_OK ||
        submit(&admin, sq) != ERR_OK) return ERR_IO;

    *sectors_out = sectors;
    return ERR_OK;
}

static err_t init(int install) {
    if (install && !hal_is_qemu_tcg()) return ERR_PERM;
    pci_device_t* dev = find_controller(install);
    if (!dev) return ERR_NOENT;
    if (install && (dev->vendor_id != 0x1b36 || dev->device_id != 0x0010)) {
        kputs("[NVMe] Installer requires a QEMU NVMe controller\n");
        return ERR_PERM;
    }
    spinlock_init(&lock, "nvme");

    uint32_t low = dev->bar[0];
    unsigned type = (low >> 1) & 3;
    if (low == 0xffffffffU || (low & 1) || (type != 0 && type != 2)) return ERR_INVAL;
    uint64_t bar = low & ~0xfU;
    if (type == 2) bar |= (uint64_t)dev->bar[1] << 32;
    if (!bar || (bar & (PAGE_SIZE - 1)) || bar >= (1ULL << 52) - PAGE_SIZE) return ERR_INVAL;

    uint64_t pml4 = vmm_get_kernel_pml4();
    /* PWT and PCD select uncacheable memory in the default x86 PAT. */
    uint64_t flags = PAGE_WRITE | PAGE_NX | (1ULL << 3) | (1ULL << 4);
    err_t e = vmm_map_page(pml4, MMIO_VA, bar, flags);
    if (e != ERR_OK) return e;
    regs = (volatile uint32_t*)MMIO_VA;
    uint32_t pci_cmd = pci_config_read(dev->bus, dev->slot, dev->func, PCI_COMMAND);
    /* Enable MMIO and bus mastering, disable INTx, preserve PCI status. */
    pci_config_write(dev->bus, dev->slot, dev->func, PCI_COMMAND,
                     (pci_cmd & 0xffffU) | 0x406U);
    uint64_t cap = rd(CAP) | ((uint64_t)rd(CAP + 4) << 32);
    uint32_t version = rd(VS);
    /* Single NVM command set, 4 KiB pages, standard QEMU doorbell stride. */
    if (!version || version == 0xffffffffU || !(cap & (1ULL << 37)) ||
        ((cap >> 48) & 0xf) || ((cap >> 32) & 0xf)) {
        kprintf("[NVMe] Unsupported controller capabilities: BAR=0x%llx CAP=0x%llx\n", bar, cap);
        return ERR_INVAL;
    }
    depth = (cap & 0xffffU) + 1;
    if (depth > DEPTH_LIMIT) depth = DEPTH_LIMIT;
    if (depth < 2) return ERR_INVAL;
    e = vmm_map_page(pml4, MMIO_VA + PAGE_SIZE, bar + PAGE_SIZE, flags);
    if (e != ERR_OK) return e;

    ready_timeout = ((cap >> 24) & 0xffU) * 500U;
    if (ready_timeout < 500) ready_timeout = 500;
    kprintf("[NVMe] %04x:%04x v%u.%u BAR=0x%llx queue depth %u\n", dev->vendor_id,
            dev->device_id, version >> 16, (version >> 8) & 0xff, bar, depth);

    uint64_t sectors;
    e = setup_controller(install, &sectors);
    if (e != ERR_OK) return e;

    block_dev_t disk = { .name = "nvme0", .block_count = sectors, .block_size = BLOCK_SIZE,
                         .read = read_blocks, .write = write_blocks };
    if (block_register(&disk) < 0) return ERR_NOSPACE;
    kprintf("[NVMe] Registered nvme0: NS1, %llu sectors of %u bytes\n", sectors, BLOCK_SIZE);
    return ERR_OK;
}

err_t nvme_init(void) { return init(0); }
err_t nvme_init_install(void) { return init(1); }
