#include "kernel.h"
#include "eventbus.h"
#include "pci.h"
#include "sched.h"
#include "service_event.h"
#include "usb_presence.h"
#include "vmm.h"

#define MAX_CONTROLLERS 4
#define PORT_BASE 0x400U
#define PORT_STRIDE 0x10U
#define PORT_CONNECTED 1U
#define PRESENCE_MMIO_VA 0xFFFFFFD000000000ULL
#define CONTROLLER_STRIDE 0x2000U
#define PAGE_CACHE_DISABLE (1ULL << 4)

struct usb_presence {
    const pci_device_t* dev;
    volatile uint8_t* regs;
    unsigned op, ports;
    uint8_t connected[255];
};

static struct usb_presence monitors[MAX_CONTROLLERS];
static unsigned count;

static int map_registers(uint64_t base, uint64_t phys, unsigned bytes) {
    uint64_t pml4 = vmm_get_kernel_pml4();
    for (unsigned off = 0; off < bytes; off += 4096) {
        uint64_t virt = base + off;
        page_entry_t* entry = vmm_walk_pagetable(pml4, virt);
        if ((!entry || !(*entry & PAGE_PRESENT)) && vmm_map_page(pml4, virt, phys + off,
                                  PAGE_PRESENT | PAGE_NX | PAGE_CACHE_DISABLE))
            return -1;
    }
    return 0;
}

static unsigned port_status(const struct usb_presence* m, unsigned index) {
    return *(volatile uint32_t*)(m->regs + m->op + PORT_BASE + PORT_STRIDE * index);
}

static int controller_available(const pci_device_t* d) {
    uint32_t id = pci_config_read(d->bus, d->slot, d->func, PCI_VENDOR_ID);
    return id == ((uint32_t)d->device_id << 16 | d->vendor_id) &&
           (pci_config_read(d->bus, d->slot, d->func, PCI_COMMAND) & 2);
}

static void observe(void* unused) {
    (void)unused;
    for (;;) {
        for (unsigned i = 0; i < count; i++) {
            struct usb_presence* m = &monitors[i];
            const pci_device_t* d = m->dev;
            if (!controller_available(d)) continue;
            unsigned bdf = ((unsigned)d->bus << 8) | ((unsigned)d->slot << 3) | d->func;
            for (unsigned p = 0; p < m->ports; p++) {
                unsigned status = port_status(m, p);
                if (status == 0xffffffffU) continue;
                unsigned connected = !!(status & PORT_CONNECTED);
                if (connected == m->connected[p]) continue;
                m->connected[p] = connected;
                eventbus_publish_activity(connected ? OP_EVENT_DEVICE_ATTACH : OP_EVENT_DEVICE_DETACH,
                    OP_DEVICE_TYPE_USB_ROOT_PORT, bdf, p + 1, (status >> 10) & 0xf);
            }
        }
        thread_sleep(100);
    }
}

void usb_presence_start(void) {
    for (int i = 0; i < pci_device_count() && count < MAX_CONTROLLERS; i++) {
        const pci_device_t* d = pci_get_device(i);
        if (!d || d->class_code != PCI_CLASS_SERIAL || d->subclass != PCI_SUBCLASS_USB ||
            d->prog_if != 0x30) continue;
        unsigned bar_type = (d->bar[0] >> 1) & 3;
        if ((d->bar[0] & 1) || (bar_type != 0 && bar_type != 2)) continue;
        uint64_t phys = d->bar[0] & ~0xfU;
        if (bar_type == 2) phys |= (uint64_t)d->bar[1] << 32;
        /* A dedicated VA keeps firmware MMIO out of the RAM direct map. */
        uint64_t base = PRESENCE_MMIO_VA + (uint64_t)i * CONTROLLER_STRIDE;
        if (phys < 0x100000 || phys >= (1ULL << 52) - CONTROLLER_STRIDE ||
            (phys & 0xfff) || map_registers(base, phys, 4096)) {
            kprintf("[USB] Root-port observation skipped: unusable firmware BAR %llx\n",
                    (unsigned long long)phys);
            continue;
        }
        /* Firmware can assign a BAR but leave memory decoding disabled.
         * Only enable MMIO decoding, never DMA, interrupts or the controller.
         * The high command dword half contains write-one-to-clear status bits. */
        unsigned command = pci_config_read(d->bus, d->slot, d->func, PCI_COMMAND) & 0xffff;
        if (!(command & 2))
            pci_config_write(d->bus, d->slot, d->func, PCI_COMMAND, command | 2);
        if (!controller_available(d)) continue;
        struct usb_presence* m = &monitors[count];
        m->regs = (volatile uint8_t*)base;
        uint32_t cap = *(volatile uint32_t*)m->regs;
        uint32_t params = *(volatile uint32_t*)(m->regs + 4);
        unsigned version = cap >> 16;
        m->op = cap & 0xff;
        m->ports = params >> 24;
        if (version < 0x96 || version > 0x1ff || m->op < 0x20 ||
            (m->op & 3) || !m->ports ||
            map_registers(base, phys, m->op + PORT_BASE + PORT_STRIDE * (m->ports - 1) + 4)) {
            if (!(command & 2))
                pci_config_write(d->bus, d->slot, d->func, PCI_COMMAND, command);
            kprintf("[USB] Root-port observation skipped: capability=%x params=%x\n", cap, params);
            continue;
        }
        m->dev = d;
        for (unsigned p = 0; p < m->ports; p++)
            m->connected[p] = !!(port_status(m, p) & PORT_CONNECTED);
        count++;
    }
    if (count) {
        thread_t* t = thread_create(observe, NULL, THREAD_DEF_PRIO, "usb-presence");
        if (t) {
            sched_add_thread(t);
            kprintf("[USB] Observing root-port presence on %u controller(s)\n", count);
        }
    }
}
