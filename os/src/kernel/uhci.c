#include "kernel.h"
#include "uhci.h"
#include "usb.h"
#include "pci.h"
#include "pmm.h"
#include "hal.h"
#include "sched.h"

/* ---- State ---- */
static uhci_state_t uhci;
static int uhci_found = 0;

/* ---- I/O helpers (16-bit) ---- */
static inline uint16_t uhci_inw(uint16_t port) { return inw(port); }
static inline void     uhci_outw(uint16_t port, uint16_t val) { outw(port, val); }
static inline uint32_t uhci_inl(uint16_t port) { return inl(port); }

/* ---- Register access ---- */
static inline uint16_t uhci_read(uint16_t off) {
    return uhci_inw(uhci.io_base + off);
}
static inline void uhci_write(uint16_t off, uint16_t val) {
    uhci_outw(uhci.io_base + off, val);
}

/* ---- DMA page allocation ---- */
static uint32_t uhci_alloc_dma_page(uint8_t** virt_out) {
    uint64_t phys = pmm_alloc_page();
    if (!phys) return 0;
    uint8_t* virt = (uint8_t*)PHYS_TO_VIRT(phys);
    kmemset(virt, 0, PAGE_SIZE);
    if (virt_out) *virt_out = virt;
    return (uint32_t)phys;
}

/* ---- TD helpers ---- */
static void td_init(uhci_td_t* td) {
    td->link = TD_LINK_TERMINATE;
    td->status = 0;
    td->token = 0;
    td->buffer = 0;
}

static void td_set_token(uhci_td_t* td, uint8_t addr, uint8_t ep,
                          uint8_t toggle, uint8_t pid, uint16_t maxlen) {
    td->token = ((uint32_t)(maxlen & 0x7FF) << TD_TOKEN_MAXLEN_SHIFT) |
                (toggle ? TD_TOKEN_DATA_TOGGLE : 0) |
                ((uint32_t)(ep & 0xF) << TD_TOKEN_EP_SHIFT) |
                ((uint32_t)(addr & 0x7F) << TD_TOKEN_ADDR_SHIFT) |
                (uint32_t)pid;
}

static void td_set_buffer(uhci_td_t* td, uint32_t phys) {
    td->buffer = phys;
}

static void td_set_link_td(uhci_td_t* td, uhci_td_t* next) {
    td->link = VIRT_TO_PHYS(next) & TD_LINK_ADDR_MASK;
}

static void td_set_active(uhci_td_t* td, uint32_t extra) {
    td->status = TD_STATUS_ACT | extra;
}

static int td_is_active(uhci_td_t* td) {
    return (td->status & TD_STATUS_ACT) != 0;
}

static int td_has_error(uhci_td_t* td) {
    return (td->status & (TD_STATUS_STALL | TD_STATUS_DBUFERR |
            TD_STATUS_BABBLE | TD_STATUS_CRC_TOUT | TD_STATUS_BITSTUFF)) != 0;
}

static int td_actual_length(uhci_td_t* td) {
    return (td->status & 0x7FF);
}

/* ---- QH helpers ---- */
static void qh_init(uhci_qh_t* qh) {
    qh->link = TD_LINK_TERMINATE;
    qh->element = TD_LINK_TERMINATE;
}

static void qh_set_element_td(uhci_qh_t* qh, uhci_td_t* td) {
    qh->element = VIRT_TO_PHYS(td) & TD_LINK_ADDR_MASK;
}

static void qh_clear_element(uhci_qh_t* qh) {
    qh->element = TD_LINK_TERMINATE;
}

/* ---- Controller reset ---- */
static int uhci_reset_controller(void) {
    int i;

    uhci_write(UHCI_USBCMD, UHCI_CMD_HCR);

    for (i = 0; i < 10000; i++) {
        if (!(uhci_read(UHCI_USBCMD) & UHCI_CMD_HCR))
            return 0;
        asm volatile("pause");
    }
    kprintf("[UHCI] reset timeout\n");
    return -1;
}

/* ---- Wait for controller to halt ---- */
static int uhci_wait_halt(int timeout_ms) {
    int i;
    for (i = 0; i < timeout_ms * 100; i++) {
        if (uhci_read(UHCI_USBSTS) & UHCI_STS_HCH)
            return 0;
        asm volatile("pause");
    }
    return -1;
}

/* ---- Port reset ---- */
static int uhci_port_reset(int port) {
    uint16_t off = (port == 1) ? UHCI_PORTSC1 : UHCI_PORTSC2;
    uint16_t val;

    kprintf("[UHCI] port reset: PORTSC before=%x cmd=%x sts=%x FLBASE=%x\n",
            uhci_read(off), uhci_read(UHCI_USBCMD), uhci_read(UHCI_USBSTS),
            inl(uhci.io_base + UHCI_FLBASE));

    /* Clear status change bits first (write-1-to-clear) */
    val = uhci_read(off);
    if (val & (UHCI_PORT_CSC | UHCI_PORT_PRC | UHCI_PORT_PEC))
        uhci_write(off, val & (UHCI_PORT_CSC | UHCI_PORT_PRC | UHCI_PORT_PEC));

    val = uhci_read(off);
    kprintf("[UHCI] port reset: PORTSC after clear=%x\n", val);

    /* Assert reset. QEMU UHCI model triggers usb_device_reset() on PR 0→1
     * transition inline (no timer). On real hardware, the controller clears
     * PR and sets PRC after ~50ms. On QEMU, we must do it manually. */
    uhci_write(off, val | UHCI_PORT_PR);
    kprintf("[UHCI] port reset: wrote PR, PORTSC readback=%x\n", uhci_read(off));

    /* Wait >= 50ms for reset (USB spec 1.1 section 7.1.7.5) */
    uint64_t deadline = hal_timer_get_ns() + 50000000ULL;
    while (hal_timer_get_ns() < deadline) asm volatile("pause");

    /* Deassert reset and enable port. On QEMU, we must manually clear PR
     * and set PE — QEMU does not auto-clear PR or set PRC/PE. */
    uhci_write(off, UHCI_PORT_PE | UHCI_PORT_CSC);
    val = uhci_read(off);
    kprintf("[UHCI] port reset: after enable, PORTSC=%x (PE=%d CCS=%d)\n",
            val, (val & UHCI_PORT_PE) ? 1 : 0, (val & UHCI_PORT_CCS) ? 1 : 0);

    if (val & UHCI_PORT_PE) {
        return 0;
    }

    /* Fallback: also try setting PE without clearing CSC */
    uhci_write(off, UHCI_PORT_PE);
    val = uhci_read(off);
    kprintf("[UHCI] port reset: fallback PORTSC=%x\n", val);
    if (val & UHCI_PORT_PE) return 0;

    kprintf("[UHCI] port %d reset failed, PORTSC=%x\n", port, val);
    return -1;
}

/* ---- Poll port status ---- */
static int uhci_port_detect(void) {
    uint16_t val = uhci_read(UHCI_PORTSC1);
    uhci.port_sc_saved = val;
    uhci.port_connected = (val & UHCI_PORT_CCS) != 0;
    uhci.port_speed = (val & UHCI_PORT_LS) ? 1 : 0;  /* LS bit = low-speed */
    return uhci.port_connected;
}

/* ---- Start/stop controller ---- */
static void uhci_start(void) {
    uhci_write(UHCI_USBSTS, 0x003F);  /* clear all status bits */
    outl(uhci.io_base + UHCI_FLBASE, (uint32_t)uhci.fl_phys);  /* 32-bit write */
    uhci_write(UHCI_FRNUM, 0);
    outb(uhci.io_base + UHCI_SOFMOD, 0x40);  /* 1ms SOF interval (8-bit) */
    uhci_write(UHCI_USBCMD, UHCI_CMD_RS | UHCI_CMD_MAXP);
    uhci.controller_started = 1;
}

static void uhci_stop(void) {
    uint16_t cmd = uhci_read(UHCI_USBCMD);
    uhci_write(UHCI_USBCMD, cmd & ~UHCI_CMD_RS);
    uhci_wait_halt(100);
    uhci.controller_started = 0;
}

/* ---- Control transfer (blocking) ---- */
/* Builds: QH -> SETUP TD -> DATA TD (if data) -> STATUS TD */
int uhci_control_transfer(uint8_t addr, uint8_t ep,
                           uint8_t* setup, uint16_t setup_len,
                           uint8_t* data, uint16_t data_len,
                           int inbound, uint32_t timeout_ms) {
    uhci_td_t* td;
    uint32_t data_phys = 0;
    int have_data = (data_len > 0 && data != 0);

    if (!uhci.initialized) return -1;

    /* Copy setup packet to DMA-accessible buffer */
    td = uhci.setup_td;
    td_init(td);
    td_set_token(td, addr, ep, 0, PID_SETUP, setup_len - 1);
    td_set_buffer(td, VIRT_TO_PHYS(setup));
    td_set_active(td, 0);

    if (have_data) {
        /* For multi-packet data, we need multiple TDs for max_pkt chunks.
         * Simplified: one TD for the whole data (works if data <= max_pkt).
         * For larger transfers, the caller should iterate. */
        data_phys = VIRT_TO_PHYS(data);

        td = uhci.data_td;
        td_init(td);
        td_set_token(td, addr, ep, 1, inbound ? PID_IN : PID_OUT,
                     (data_len - 1) & 0x7FF);
        td_set_buffer(td, data_phys);
        td_set_active(td, 0);
        td_set_link_td(uhci.setup_td, uhci.data_td);

        /* Status phase: opposite direction, DATA1, zero-length */
        td = uhci.status_td;
        td_init(td);
        td_set_token(td, addr, ep, 1, inbound ? PID_OUT : PID_IN,
                     TD_MAXLEN_ZERO);
        td_set_buffer(td, 0);
        td_set_active(td, 0);
        td_set_link_td(uhci.data_td, uhci.status_td);
    } else {
        /* No data: status phase directly after setup */
        td = uhci.status_td;
        td_init(td);
        td_set_token(td, addr, ep, 1, inbound ? PID_OUT : PID_IN,
                     TD_MAXLEN_ZERO);
        td_set_buffer(td, 0);
        td_set_active(td, 0);
        td_set_link_td(uhci.setup_td, uhci.status_td);
    }

    /* Link QH to setup TD and insert QH into the frame list.
     * UHCI frame list entry format:
     *   bit 0 = terminate (1 = no element)
     *   bit 1 = QH select (1 = QH, 0 = TD)
     *   bits 31:4 = physical address (16-byte aligned)
     * The controller processes fl[frnum] at each SOF (every 1ms). We link
     * the current frame and several upcoming frames so the controller picks
     * up the QH on the next SOF. */
    qh_set_element_td(uhci.rh_qh, uhci.setup_td);
    uint32_t qh_link = (VIRT_TO_PHYS(uhci.rh_qh) & TD_LINK_ADDR_MASK) | TD_LINK_QH;
    uint16_t frnum = uhci_read(UHCI_FRNUM) & UHCI_FRAME_LIST_MASK;
    for (int f = 0; f < 8; f++) {
        uhci.fl_virt[(frnum + f) & UHCI_FRAME_LIST_MASK] = qh_link;
    }
    asm volatile("mfence" ::: "memory");

    /* Wait for status TD to complete */
    td = uhci.status_td;
    uint64_t deadline = hal_timer_get_ns() + (uint64_t)timeout_ms * 1000000ULL;
    while (td_is_active(td)) {
        if (hal_timer_get_ns() > deadline) {
            qh_clear_element(uhci.rh_qh);
            /* Restore frame list entries */
            for (int f = 0; f < 8; f++)
                uhci.fl_virt[(frnum + f) & UHCI_FRAME_LIST_MASK] = UHCI_LINK_TERMINATE;
            kprintf("[UHCI] control xfer timeout addr=%u ep=%u frnum=%u fl[frnum]=%x\n",
                    addr, ep, frnum, uhci.fl_virt[frnum]);
            return -1;
        }
        asm volatile("pause");
    }

    /* Unlink QH and restore frame list entries */
    qh_clear_element(uhci.rh_qh);
    for (int f = 0; f < 8; f++)
        uhci.fl_virt[(frnum + f) & UHCI_FRAME_LIST_MASK] = UHCI_LINK_TERMINATE;

    /* Check for errors */
    if (td_has_error(td)) {
        kprintf("[UHCI] control xfer error addr=%u ep=%u status=%x\n",
                addr, ep, td->status);
        return -1;
    }

    return 0;
}

/* ---- Interrupt IN transfer (blocking, for initial setup) ---- */
static uint8_t int_data_toggle = 0;  /* track toggle across polls */

int uhci_interrupt_in(uint8_t addr, uint8_t ep,
                       uint8_t* data, uint16_t len,
                       uint32_t timeout_ms) {
    uhci_td_t* td;

    if (!uhci.initialized) return -1;

    /* Use the interrupt TD slot 0 for a one-shot transfer */
    td = uhci.int_tds[0];
    td_init(td);
    td_set_token(td, addr, ep, int_data_toggle, PID_IN, (len - 1) & 0x7FF);
    td_set_buffer(td, uhci.int_buf_phys_page);
    td_set_active(td, 0);

    /* Link interrupt QH to TD and insert into frame list */
    qh_set_element_td(uhci.int_qh, td);
    uint32_t qh_link = (VIRT_TO_PHYS(uhci.int_qh) & TD_LINK_ADDR_MASK) | TD_LINK_QH;
    uint16_t frnum = uhci_read(UHCI_FRNUM) & UHCI_FRAME_LIST_MASK;
    for (int f = 0; f < 8; f++) {
        uhci.fl_virt[(frnum + f) & UHCI_FRAME_LIST_MASK] = qh_link;
    }
    asm volatile("mfence" ::: "memory");

    /* Poll for completion */
    uint64_t deadline = hal_timer_get_ns() + (uint64_t)timeout_ms * 1000000ULL;
    while (td_is_active(td)) {
        if (hal_timer_get_ns() > deadline) {
            qh_clear_element(uhci.int_qh);
            for (int f = 0; f < 8; f++)
                uhci.fl_virt[(frnum + f) & UHCI_FRAME_LIST_MASK] = UHCI_LINK_TERMINATE;
            return -1;
        }
        asm volatile("pause");
    }

    qh_clear_element(uhci.int_qh);
    for (int f = 0; f < 8; f++)
        uhci.fl_virt[(frnum + f) & UHCI_FRAME_LIST_MASK] = UHCI_LINK_TERMINATE;

    /* TD completed — check status */
    uint32_t sts = td->status;
    uint32_t tok = td->token;
    if (sts & TD_STATUS_NAK) {
        /* NAK = device has no data, normal for idle keyboard */
    } else if (sts & (TD_STATUS_STALL | TD_STATUS_CRC_TOUT | TD_STATUS_BABBLE)) {
        kprintf("[UHCI] int_in error addr=%u ep=%u status=%x token=%x\n", addr, ep, sts, tok);
        return -1;
    }

    int actual = td_actual_length(td);
    if (actual > 0 && actual <= len) {
        uint8_t* buf = (uint8_t*)PHYS_TO_VIRT(uhci.int_buf_phys_page);
        kmemcpy(data, buf, actual);
    }

    /* Flip toggle for next transfer */
    int_data_toggle ^= 1;

    return actual;
}

/* ---- PCI discovery + init ---- */
void uhci_init(void) {
    pci_device_t* dev = 0;
    int i, n = pci_device_count();
    uint32_t bar0;
    uint16_t cmd;

    kmemset(&uhci, 0, sizeof(uhci));

    /* Dump all PCI devices */
    kprintf("[UHCI] PCI scan: %d devices total\n", n);
    for (i = 0; i < n; i++) {
        pci_device_t* d = pci_get_device(i);
        kprintf("[UHCI]   [%d] %u:%u.%u vend=%04x dev=%04x class=%02x sub=%02x prog=%02x irq=%u\n",
                i, d->bus, d->slot, d->func,
                d->vendor_id, d->device_id,
                d->class_code, d->subclass, d->prog_if, d->irq_line);
    }

    /* Scan PCI for UHCI controllers */
    for (i = 0; i < n; i++) {
        dev = pci_get_device(i);
        if (dev->class_code == PCI_CLASS_SERIAL &&
            dev->subclass == PCI_SUBCLASS_USB &&
            dev->prog_if == PCI_PROG_IF_UHCI) {
            kprintf("[UHCI] found at PCI %u:%u.%u (vendor=%04x dev=%04x IRQ=%u)\n",
                    dev->bus, dev->slot, dev->func,
                    dev->vendor_id, dev->device_id, dev->irq_line);
            break;
        }
    }
    if (i == n) {
        kprintf("[UHCI] no UHCI controller found\n");
        return;
    }

    uhci_found = 1;
    uhci.irq_line = dev->irq_line;

    /* Enable bus mastering + I/O space access */
    pci_enable_bus_mastering(dev);
    cmd = pci_config_read(dev->bus, dev->slot, dev->func, 0x04);
    cmd |= 0x0001;  /* I/O Space Enable */
    pci_config_write(dev->bus, dev->slot, dev->func, 0x04, cmd);

    /* Dump all BARs directly from config space */
    for (int b = 0; b < 6; b++) {
        uint32_t raw = pci_config_read(dev->bus, dev->slot, dev->func, 0x10 + b*4);
        kprintf("[UHCI] BAR%d (raw) = %08x  cached=%08x\n", b, raw, dev->bar[b]);
    }
    kprintf("[UHCI] IRQ line %u, status_reg=%x\n", dev->irq_line,
            pci_config_read(dev->bus, dev->slot, dev->func, 0x04));

    /* Find I/O BAR — scan all 6 BARs */
    for (int b = 0; b < 6; b++) {
        bar0 = pci_config_read(dev->bus, dev->slot, dev->func, 0x10 + b*4);
        if ((bar0 & 0x01) && bar0 != 0) {  /* I/O BAR, bit 0 set */
            uhci.io_base = (uint16_t)(bar0 & 0xFFFC);
            kprintf("[UHCI] Using BAR%d, I/O base: %04x\n", b, uhci.io_base);
            break;
        }
    }
    if (!uhci.io_base) {
        kprintf("[UHCI] No I/O BAR found — cannot initialize\n");
        return;
    }
    kprintf("[UHCI] I/O base: %04x\n", uhci.io_base);

    /* Halt the controller before reset */
    uhci_stop();

    /* Reset the controller */
    if (uhci_reset_controller() < 0) return;
    kprintf("[UHCI] controller reset done\n");

    /* Verify controller halted after reset */
    if (uhci_wait_halt(100) < 0) {
        kprintf("[UHCI] controller not halted after reset\n");
        return;
    }

    /* Allocate frame list (4KB, 4KB-aligned) */
    uhci.fl_phys = uhci_alloc_dma_page((uint8_t**)&uhci.fl_virt);
    if (!uhci.fl_phys) {
        kprintf("[UHCI] failed to allocate frame list\n");
        return;
    }
    /* Initialize all frame list entries to terminate */
    for (i = 0; i < UHCI_FRAME_LIST_SIZE; i++) {
        uhci.fl_virt[i] = UHCI_LINK_TERMINATE;
    }

    /* Allocate DMA buffer for control transfer structures */
    uhci.ctrl_buf_phys = uhci_alloc_dma_page(&uhci.ctrl_buf_virt);
    if (!uhci.ctrl_buf_phys) {
        kprintf("[UHCI] failed to allocate control buffer\n");
        return;
    }
    uhci.rh_qh    = (uhci_qh_t*)(uhci.ctrl_buf_virt + 0x000);
    uhci.setup_td = (uhci_td_t*)(uhci.ctrl_buf_virt + 0x010);
    uhci.data_td  = (uhci_td_t*)(uhci.ctrl_buf_virt + 0x020);
    uhci.status_td= (uhci_td_t*)(uhci.ctrl_buf_virt + 0x030);

    /* Initialize QH and TDs */
    qh_init(uhci.rh_qh);
    td_init(uhci.setup_td);
    td_init(uhci.data_td);
    td_init(uhci.status_td);

    /* Allocate DMA buffer for interrupt IN transfers */
    uhci.int_buf_phys = uhci_alloc_dma_page(&uhci.int_buf_virt);
    if (!uhci.int_buf_phys) {
        kprintf("[UHCI] failed to allocate interrupt buffer\n");
        return;
    }
    uhci.int_qh = (uhci_qh_t*)(uhci.int_buf_virt + 0x000);
    uhci.int_tds[0] = (uhci_td_t*)(uhci.int_buf_virt + 0x010);
    uhci.int_tds[1] = (uhci_td_t*)(uhci.int_buf_virt + 0x020);
    uhci.int_tds[2] = (uhci_td_t*)(uhci.int_buf_virt + 0x030);
    uhci.int_tds[3] = (uhci_td_t*)(uhci.int_buf_virt + 0x040);
    uhci.int_buf_phys_page = uhci_alloc_dma_page(0);
    if (!uhci.int_buf_phys_page) {
        kprintf("[UHCI] failed to allocate interrupt data buffer\n");
        return;
    }

    qh_init(uhci.int_qh);
    for (i = 0; i < 4; i++) td_init(uhci.int_tds[i]);

    /* Start the controller */
    uhci_start();
    kprintf("[UHCI] controller started\n");

    /* Detect device on root port */
    for (i = 0; i < 50; i++) {
        if (uhci_port_detect()) break;
        thread_sleep(20);
    }

    if (uhci.port_connected) {
        kprintf("[UHCI] device connected on port 1 (speed=%s)\n",
                uhci.port_speed ? "low" : "full");

        /* Reset the port */
        if (uhci_port_reset(1) == 0) {
            /* Re-check port status after reset */
            uhci_port_detect();
            uhci.initialized = 1;
            kprintf("[UHCI] port 1 reset complete, PORTSC=%x\n",
                    uhci.port_sc_saved);
        } else {
            kprintf("[UHCI] port 1 reset failed\n");
        }
    } else {
        kprintf("[UHCI] no device on port 1\n");
        /* Still mark as initialized for testing */
        uhci.initialized = 1;
    }

    kprintf("[UHCI] init complete (irq=%u)\n", uhci.irq_line);
}

int uhci_present(void) {
    return uhci_found;
}
