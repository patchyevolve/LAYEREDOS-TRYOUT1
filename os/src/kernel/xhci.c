#include "kernel.h"
#include "xhci.h"
#include "pci.h"
#include "hal.h"
#include "pmm.h"
#include "sched.h"
#include "keyboard.h"

#define XHCI_MMIO_SIZE   0x4000

#define XHCI_CAP_HCS0     0x04
#define XHCI_CAP_HCS1     0x08
#define XHCI_CAP_HCC1     0x10
#define XHCI_CAP_DBOFF    0x14
#define XHCI_CAP_RTSOFF   0x18

#define XHCI_OP_USBCMD    0x00
#define XHCI_OP_USBSTS    0x04
#define XHCI_OP_CRCR      0x18
#define XHCI_OP_DCBAAP    0x30
#define XHCI_OP_CONFIG    0x38
#define XHCI_OP_PORTSC(n) (0x400 + ((n) - 1) * 0x10)

#define XHCI_RT_INTR0    0x20
#define XHCI_RT_IMAN      0x00
#define XHCI_RT_IMOD      0x04
#define XHCI_RT_ERSTSZ    0x08
#define XHCI_RT_ERSTBA    0x10
#define XHCI_RT_ERDP      0x18

#define XHCI_USBCMD_RS     0x1
#define XHCI_USBCMD_HCRST  0x2
#define XHCI_USBCMD_INTE   0x4

#define XHCI_USBSTS_HCH    0x1
#define XHCI_USBSTS_EINT   0x8
#define XHCI_USBSTS_PCD    0x10
#define XHCI_USBSTS_CNR    0x800

#define XHCI_CRCR_RCS      0x1

#define XHCI_IMAN_IP       0x1
#define XHCI_IMAN_IE       0x2

#define XHCI_ERDP_EHB      0x8

#define XHCI_PORT_CCS      0x1
#define XHCI_PORT_PED      0x2
#define XHCI_PORT_PR       0x10
#define XHCI_PORT_PP       0x200
#define XHCI_PORT_CSC      0x20000
#define XHCI_PORT_PRC      0x200000

#define XHCI_TRB_C         0x1
#define XHCI_TRB_IOC       0x20
#define XHCI_TRB_IDT       0x40
#define XHCI_TRB_BSR       0x200
#define XHCI_TRB_TC        0x2
#define XHCI_TRB_TRT_SHIFT 16
#define XHCI_TRB_DIR       0x10000
#define XHCI_TRB_TYPE_SHIFT 10
#define XHCI_TRB_TYPE_MASK 0x3F
#define XHCI_TRB_SLOTID_SHIFT 24
#define XHCI_TRB_EPID_SHIFT 16

#define TR_NORMAL              1
#define TR_SETUP               2
#define TR_DATA                3
#define TR_STATUS              4
#define TR_LINK                6
#define CR_ENABLE_SLOT         9
#define CR_ADDRESS_DEVICE     12
#define CR_CONFIGURE_ENDPOINT 13
#define ER_TRANSFER           32
#define ER_COMMAND_COMPLETE   33
#define ER_PORT_STATUS_CHANGE 34

#define XHCI_CC_SUCCESS        1
#define XHCI_CC_SHORT_PACKET  13

#define CR_RING_TRBS   32
#define ER_RING_TRBS   64
#define EP_RING_TRBS   16
#define EP1_BUFS       8

#define XHCI_EP_TYPE_CONTROL    4
#define XHCI_EP_TYPE_INTR_IN    7

#define XHCI_EP0_MPS     8
#define XHCI_EP1_MPS     8

enum {
    XHCI_DEV_NONE = 0,
    XHCI_DEV_RESET,
    XHCI_DEV_ENABLE,
    XHCI_DEV_ADDRESS,
    XHCI_DEV_CONFIG,
    XHCI_DEV_ENUM,
    XHCI_DEV_RUN,
};

typedef struct __attribute__((packed)) {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
} xhci_trb_t;

typedef struct {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
    int      in;
    uint64_t data_phys;
    int      data_len;
} xhci_ctl_t;

static struct {
    uint64_t bar;
    uint64_t opbase;
    pci_device_t* dev;

    uint32_t caplength;
    uint32_t dboff;
    uint32_t rtsoff;
    uint32_t maxslots;
    uint32_t maxintrs;
    uint32_t maxports;
    uint32_t nscratch;

    uint64_t dcbaa_phys;
    uint64_t dcbaa_virt;
    uint64_t scratch_arr_phys;
    uint64_t scratch_phys[8];
    uint64_t cr_phys;
    uint64_t er_phys;
    uint64_t erst_phys;
    uint64_t ictx_phys;
    uint64_t octx_phys;
    uint64_t ep0_phys;
    uint64_t ep1_phys;

    uint64_t cr_virt;
    uint64_t er_virt;
    uint64_t erst_virt;
    uint64_t ictx_virt;
    uint64_t octx_virt;
    uint64_t ep0_virt;
    uint64_t ep1_virt;

    uint32_t cr_ccs;
    uint32_t cr_enq;
    uint32_t er_ccs;
    uint32_t er_deq;
    uint32_t ep0_enq;
    uint32_t ep0_ccs;
    uint32_t ep1_enq;
    uint32_t ep1_ccs;

    int      cmd_done;
    int      cmd_ok;
    uint32_t cmd_slot;

    int      ctl_done;
    int      ctl_ok;

    int      dev_state;
    int      dev_port;
    int      dev_slot;
    int      port_scan_logged;
    int      cmd_dbg;
    int      enable_ticks;

    uint32_t irq_count;
    uint32_t events_seen;

    uint8_t  ep1_rep[EP1_BUFS][8];
    uint8_t  prev_mods;
    uint8_t  prev_keys[6];

    uint32_t status;
} xhci;

static inline uint32_t xhci_r32(uint64_t off) {
    return *(volatile uint32_t*)(xhci.bar + off);
}

static inline void xhci_w32(uint64_t off, uint32_t v) {
    *(volatile uint32_t*)(xhci.bar + off) = v;
}

static inline uint32_t xhci_op_r32(uint64_t off) {
    return *(volatile uint32_t*)(xhci.opbase + off);
}

static inline void xhci_op_w32(uint64_t off, uint32_t v) {
    *(volatile uint32_t*)(xhci.opbase + off) = v;
}

static void xhci_pause(void) {
    asm volatile("pause");
}

static uint64_t xhci_alloc_page(void) {
    uint64_t phys = pmm_alloc_page();
    if (phys) {
        kmemset((void*)PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
    }
    return phys;
}

static void xhci_trb_write(uint64_t ring_virt, uint32_t idx, uint64_t param,
                           uint32_t status, uint32_t control) {
    volatile xhci_trb_t* trb = (volatile xhci_trb_t*)(ring_virt + idx * 16);
    trb->parameter = param;
    trb->status = status;
    trb->control = control;
}

static uint32_t xhci_trb_type(const xhci_trb_t* t) {
    return (t->control >> XHCI_TRB_TYPE_SHIFT) & XHCI_TRB_TYPE_MASK;
}

static void xhci_drain_events(void);

static void xhci_post_cmd(uint32_t type, uint32_t slotid, uint64_t param) {
    xhci_trb_write(xhci.cr_virt, xhci.cr_enq, param, 0,
                   (slotid << XHCI_TRB_SLOTID_SHIFT) |
                   ((type & XHCI_TRB_TYPE_MASK) << XHCI_TRB_TYPE_SHIFT) |
                   xhci.cr_ccs);
    xhci.cr_enq = (xhci.cr_enq + 1) % CR_RING_TRBS;
    if (xhci.cr_enq == 0) {
        xhci.cr_ccs ^= 1;
    }
    xhci.cmd_done = 0;
    asm volatile("sfence" ::: "memory");
    xhci_w32(xhci.dboff, 0);
}

static void xhci_ring_ep1_doorbell(void) {
    asm volatile("sfence" ::: "memory");
    xhci_w32(xhci.dboff + xhci.dev_slot * 0x20, 3);
}

static void xhci_refill_ep1(void) {
    uint32_t idx = xhci.ep1_enq;
    uint64_t buf = xhci.ep1_phys + 0x100 + idx * 8;
    xhci_trb_write(xhci.ep1_virt, idx, buf, XHCI_EP1_MPS,
                   XHCI_TRB_IOC | (TR_NORMAL << XHCI_TRB_TYPE_SHIFT) |
                   xhci.ep1_ccs);
    xhci.ep1_enq = (xhci.ep1_enq + 1) % EP_RING_TRBS;
    if (xhci.ep1_enq == 0) {
        xhci.ep1_ccs ^= 1;
    }
}

static void xhci_start_ep1(void) {
    int i;
    xhci.ep1_enq = 0;
    xhci.ep1_ccs = 1;
    for (i = 0; i < EP1_BUFS; i++) {
        xhci_refill_ep1();
    }
    xhci_ring_ep1_doorbell();
}

static const char hid_map[256] = {
    [0x04] = 'a', [0x05] = 'b', [0x06] = 'c', [0x07] = 'd',
    [0x08] = 'e', [0x09] = 'f', [0x0A] = 'g', [0x0B] = 'h',
    [0x0C] = 'i', [0x0D] = 'j', [0x0E] = 'k', [0x0F] = 'l',
    [0x10] = 'm', [0x11] = 'n', [0x12] = 'o', [0x13] = 'p',
    [0x14] = 'q', [0x15] = 'r', [0x16] = 's', [0x17] = 't',
    [0x18] = 'u', [0x19] = 'v', [0x1A] = 'w', [0x1B] = 'x',
    [0x1C] = 'y', [0x1D] = 'z',
    [0x1E] = '1', [0x1F] = '2', [0x20] = '3', [0x21] = '4',
    [0x22] = '5', [0x23] = '6', [0x24] = '7', [0x25] = '8',
    [0x26] = '9', [0x27] = '0',
    [0x28] = '\n', [0x29] = 27, [0x2A] = '\b', [0x2B] = '\t',
    [0x2C] = ' ', [0x2D] = '-', [0x2E] = '=', [0x2F] = '[',
    [0x30] = ']', [0x31] = '\\', [0x33] = ';', [0x34] = '\'',
    [0x35] = '`', [0x36] = ',', [0x37] = '.', [0x38] = '/',
    [0x4C] = 127,
};

static const char hid_shift_map[256] = {
    [0x1E] = '!', [0x1F] = '@', [0x20] = '#', [0x21] = '$',
    [0x22] = '%', [0x23] = '^', [0x24] = '&', [0x25] = '*',
    [0x26] = '(', [0x27] = ')',
    [0x2D] = '_', [0x2E] = '+', [0x2F] = '{', [0x30] = '}',
    [0x31] = '|', [0x33] = ':', [0x34] = '"', [0x35] = '~',
    [0x36] = '<', [0x37] = '>', [0x38] = '?',
};

static void xhci_push_key(uint8_t k, int shift) {
    char c = shift ? hid_shift_map[k] : hid_map[k];
    if (!c && shift && k >= 0x04 && k <= 0x1D) {
        c = (char)(hid_map[k] - 32);
    }
    if (c) {
        keyboard_push_char(c);
    }
}

static void xhci_keyboard_report(const uint8_t* rep) {
    uint8_t mods = rep[0];
    int shift = (mods & 0x02) || (mods & 0x20);
    uint8_t cur[6];
    int i, j;

    for (i = 0; i < 6; i++) {
        cur[i] = rep[2 + i];
    }
    for (i = 0; i < 6; i++) {
        uint8_t k = cur[i];
        int held = 0;
        if (k == 0xE0 || k == 0xE1 || k == 0xE2 || k == 0xE4 ||
            k == 0xE5 || k == 0xE6 || k == 0xE7) {
            continue;
        }
        for (j = 0; j < 6; j++) {
            if (xhci.prev_keys[j] == k) {
                held = 1;
                break;
            }
        }
        if (!held && k) {
            xhci_push_key(k, shift);
        }
    }
    for (i = 0; i < 6; i++) {
        xhci.prev_keys[i] = cur[i];
    }
    xhci.prev_mods = mods;
}

static void xhci_parse_report(const uint8_t* rep) {
    int i;
    int empty = 1;
    for (i = 2; i < 8; i++) {
        if (rep[i]) {
            empty = 0;
            break;
        }
    }
    if (empty && rep[0] == xhci.prev_mods) {
        xhci.prev_mods = rep[0];
        return;
    }
    xhci_keyboard_report(rep);
    xhci.status |= XHCI_ST_KEYS;
}

static void xhci_handle_transfer(const xhci_trb_t* t) {
    uint32_t epid = (t->control >> XHCI_TRB_EPID_SHIFT) & 0x1F;
    uint32_t ccode = t->status >> 24;
    if (epid == 1) {
        xhci.ctl_done = 1;
        xhci.ctl_ok = (ccode == XHCI_CC_SUCCESS) ||
                      (ccode == XHCI_CC_SHORT_PACKET);
    } else if (epid == 3 && ccode == XHCI_CC_SUCCESS) {
        uint32_t idx = (uint32_t)((t->parameter - xhci.ep1_phys) / 16);
        if (idx < EP1_BUFS) {
            xhci_parse_report(xhci.ep1_rep[idx]);
        }
        xhci_refill_ep1();
        xhci_ring_ep1_doorbell();
    }
}

static void xhci_handle_event(const xhci_trb_t* t) {
    uint32_t type = xhci_trb_type(t);
    uint32_t ccode = t->status >> 24;
    switch (type) {
    case ER_COMMAND_COMPLETE:
        xhci.cmd_done = 1;
        xhci.cmd_ok = (ccode == XHCI_CC_SUCCESS);
        xhci.cmd_slot = t->control >> XHCI_TRB_SLOTID_SHIFT;
        if (!xhci.cmd_ok) {
            volatile xhci_trb_t* er = (volatile xhci_trb_t*)xhci.er_virt;
            kprintf("[XHCI] command completion error: ccode=%u slot=%u "
                    "param=%x (er_deq=%u)\n", ccode, xhci.cmd_slot,
                    (uint32_t)t->parameter, xhci.er_deq);
             er0 st=%x p=%x ctl=%x | er1 st=%x p=%x "
                    "ctl=%x | er2 st=%x p=%x ctl=%x\n",
                    er[0].status, (uint32_t)er[0].parameter, er[0].control,
                    er[1].status, (uint32_t)er[1].parameter, er[1].control,
                    er[2].status, (uint32_t)er[2].parameter, er[2].control);
             cr1 ctl=%x (type=%u) cr2 ctl=%x (type=%u)\n",
                    *(volatile uint32_t*)((uint8_t*)xhci.cr_virt + 28),
                    (*(volatile uint32_t*)((uint8_t*)xhci.cr_virt + 28)
                        >> 10) & 0x3F,
                    *(volatile uint32_t*)((uint8_t*)xhci.cr_virt + 44),
                    (*(volatile uint32_t*)((uint8_t*)xhci.cr_virt + 44)
                        >> 10) & 0x3F);
            uint64_t ictx_phys =
                *(volatile uint64_t*)((uint8_t*)xhci.cr_virt + 16);
            volatile uint32_t* iw = (volatile uint32_t*)xhci.ictx_virt;
             cr1 param=%x (%%64=%u) ictx=%x (%%64=%u) "
                    "ictl=%x,%x\n",
                    (uint32_t)ictx_phys, (uint32_t)(ictx_phys % 64),
                    (uint32_t)xhci.ictx_phys,
                    (uint32_t)(xhci.ictx_phys % 64),
                    iw[0], iw[1]);
             slotctx=%x,%x,%x,%x ep0=%x,%x,%x,%x,%x\n",
                    iw[8], iw[9], iw[10], iw[11],
                    iw[16], iw[17], iw[18], iw[19], iw[20]);
            volatile uint64_t* dcbaa =
                (volatile uint64_t*)xhci.dcbaa_virt;
            volatile uint32_t* ow =
                (volatile uint32_t*)xhci.octx_virt;
             dcbaa[1]=%x octx=%x octx_ctx=%x,%x,%x,%x\n",
                    (uint32_t)dcbaa[1], (uint32_t)xhci.octx_phys,
                    ow[0], ow[1], ow[2], ow[3]);
        }
        break;
    case ER_TRANSFER:
        xhci_handle_transfer(t);
        break;
    default:
        break;
    }
}

static void xhci_advance_erdp(void) {
    uint64_t erdp = xhci.er_phys + xhci.er_deq * 16;
    asm volatile("sfence" ::: "memory");
    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERDP + 4, (uint32_t)(erdp >> 32));
    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERDP, (uint32_t)erdp | XHCI_ERDP_EHB);
}

static void xhci_drain_events(void) {
    volatile xhci_trb_t* er = (volatile xhci_trb_t*)xhci.er_virt;
    int rounds;
    for (rounds = 0; rounds < 4; rounds++) {
        int processed = 0;
        while (((er[xhci.er_deq].control & XHCI_TRB_C) ? 1 : 0) == xhci.er_ccs) {
            xhci_trb_t t = *(volatile xhci_trb_t*)&er[xhci.er_deq];
            xhci.events_seen = 1;
            xhci_handle_event(&t);
            xhci.er_deq = (xhci.er_deq + 1) % ER_RING_TRBS;
            if (xhci.er_deq == 0) {
                xhci.er_ccs ^= 1;
            }
            processed = 1;
        }
        if (!processed) {
            break;
        }
        xhci_advance_erdp();
        if (!(xhci_r32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERDP) & XHCI_ERDP_EHB)) {
            break;
        }
    }
    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_IMAN, XHCI_IMAN_IP | XHCI_IMAN_IE);
}

static int xhci_ctl_transfer(const xhci_ctl_t* req) {
    uint32_t idx = xhci.ep0_enq;
    uint64_t setup = (uint64_t)req->bmRequestType |
                     ((uint64_t)req->bRequest << 8) |
                     ((uint64_t)req->wValue << 16) |
                     ((uint64_t)req->wIndex << 32) |
                     ((uint64_t)req->wLength << 48);
    uint32_t trt = req->in ? 2 : (req->data_len ? 3 : 0);

    xhci_trb_write(xhci.ep0_virt, idx, setup, 8 | (trt << XHCI_TRB_TRT_SHIFT),
                   XHCI_TRB_IDT | (TR_SETUP << XHCI_TRB_TYPE_SHIFT) |
                   xhci.ep0_ccs);
    idx = (idx + 1) % EP_RING_TRBS;
    if (idx == 0) {
        xhci.ep0_ccs ^= 1;
    }
    if (req->data_len > 0) {
        xhci_trb_write(xhci.ep0_virt, idx, req->data_phys, req->data_len,
                       (req->in ? XHCI_TRB_DIR : 0) |
                       (TR_DATA << XHCI_TRB_TYPE_SHIFT) | xhci.ep0_ccs);
        idx = (idx + 1) % EP_RING_TRBS;
        if (idx == 0) {
            xhci.ep0_ccs ^= 1;
        }
    }
    xhci_trb_write(xhci.ep0_virt, idx, 0, 0,
                   (req->in ? 0 : XHCI_TRB_DIR) | XHCI_TRB_IOC |
                   (TR_STATUS << XHCI_TRB_TYPE_SHIFT) | xhci.ep0_ccs);
    xhci.ep0_enq = (idx + 1) % EP_RING_TRBS;
    if (xhci.ep0_enq == 0) {
        xhci.ep0_ccs ^= 1;
    }
    xhci.ctl_done = 0;
    asm volatile("sfence" ::: "memory");
    xhci_w32(xhci.dboff + xhci.dev_slot * 0x20, 1);
    return 0;
}

static int xhci_ctl_wait(void) {
    int i;
    for (i = 0; i < 500 && !xhci.ctl_done; i++) {
        xhci_drain_events();
        if (!xhci.ctl_done) {
            thread_sleep(1);
        }
    }
    return xhci.ctl_ok ? 0 : -1;
}

static void xhci_setup_slot_ctx(uint64_t ictx_virt, uint32_t port,
                                uint32_t speed) {
    volatile uint32_t* dw = (volatile uint32_t*)ictx_virt;
    dw[8] = (speed & 0xF) << 20;
    dw[9] = (port & 0xFF) << 16;
    dw[10] = 0;
    dw[11] = 1u << 27;
    kprintf("[XHCI] slot input: port=%u speed=%u DW0=%x DW1=%x DW3=%x\n",
            port, speed, dw[8], dw[9], dw[11]);
}

static void xhci_setup_ep0_ctx(uint64_t ictx_virt) {
    volatile uint32_t* dw = (volatile uint32_t*)ictx_virt;
    dw[16] = 0;
    dw[17] = (XHCI_EP0_MPS << 16) | (XHCI_EP_TYPE_CONTROL << 3) |
             (3 << 1);
    dw[18] = (uint32_t)(xhci.ep0_phys | 1);
    dw[19] = (uint32_t)(xhci.ep0_phys >> 32);
    dw[20] = (XHCI_EP0_MPS << 16) | XHCI_EP0_MPS;
    dw[21] = 0;
    xhci.ep0_ccs = 1;
    xhci.ep0_enq = 0;
}

static void xhci_setup_ep1_ctx(uint64_t ictx_virt) {
    volatile uint32_t* dw = (volatile uint32_t*)ictx_virt;
    dw[32] = (10 << 16);
    dw[33] = (XHCI_EP1_MPS << 16) | (3 << 1) |
             (XHCI_EP_TYPE_INTR_IN << 3);
    dw[34] = (uint32_t)(xhci.ep1_phys | 1);
    dw[35] = (uint32_t)(xhci.ep1_phys >> 32);
    dw[36] = (XHCI_EP1_MPS << 16) | XHCI_EP1_MPS;
    dw[37] = 0;
    xhci.ep1_ccs = 1;
    xhci.ep1_enq = 0;
}

static void xhci_dev_service(void) {
    uint64_t portsc;
    switch (xhci.dev_state) {
    case XHCI_DEV_NONE: {
        uint32_t p;
        for (p = 1; p <= xhci.maxports; p++) {
            portsc = xhci_op_r32(XHCI_OP_PORTSC(p));
            if ((portsc & XHCI_PORT_CCS) && !(portsc & XHCI_PORT_PED)) {
                xhci.dev_port = p;
                xhci.status |= XHCI_ST_PORT;
                xhci_op_w32(XHCI_OP_PORTSC(p), portsc | XHCI_PORT_PR);
                xhci.dev_state = XHCI_DEV_RESET;
                kprintf("[XHCI] port %u: device connected, resetting\n", p);
                return;
            }
        }
        if (!xhci.port_scan_logged) {
            xhci.port_scan_logged = 1;
            for (p = 1; p <= xhci.maxports; p++) {
                kprintf("[XHCI] port %u: portsc=%x\n", p,
                        xhci_op_r32(XHCI_OP_PORTSC(p)));
            }
        }
        break;
    }
    case XHCI_DEV_RESET: {
        portsc = xhci_op_r32(XHCI_OP_PORTSC(xhci.dev_port));
        if (portsc & XHCI_PORT_PRC) {
            xhci_op_w32(XHCI_OP_PORTSC(xhci.dev_port),
                     portsc | XHCI_PORT_PRC);
            if (portsc & XHCI_PORT_PED) {
                xhci.dev_state = XHCI_DEV_ENABLE;
                xhci_post_cmd(CR_ENABLE_SLOT, 0, 0);
                kprintf("[XHCI] port %u: reset done, enabling slot\n",
                        xhci.dev_port);
            } else {
                xhci.dev_state = XHCI_DEV_NONE;
            }
        }
        break;
    }
    case XHCI_DEV_ENABLE:
        if (xhci.cmd_done) {
            if (xhci.cmd_ok && xhci.cmd_slot != 0) {
                xhci.dev_slot = xhci.cmd_slot;
                xhci.status |= XHCI_ST_ADDRESSED;
                *(volatile uint64_t*)(xhci.dcbaa_virt + xhci.dev_slot * 8) =
                    xhci.octx_phys;
                kmemset((void*)xhci.ictx_virt, 0, PAGE_SIZE);
                *(volatile uint32_t*)(xhci.ictx_virt + 0) = 0;
                *(volatile uint32_t*)(xhci.ictx_virt + 4) = 0x3;
                xhci_setup_slot_ctx(xhci.ictx_virt, xhci.dev_port,
                                    (xhci_op_r32(XHCI_OP_PORTSC(
                                        xhci.dev_port)) >> 10) & 0xF);
                xhci_setup_ep0_ctx(xhci.ictx_virt);
                if (smp_cpu_id() != 0) {
                    /* Non-BSP CPU: skip ADDRESS_DEVICE, let BSP handle it */
                    xhci.dev_state = XHCI_DEV_NONE;
                    break;
                }
                xhci_post_cmd(CR_ADDRESS_DEVICE, xhci.dev_slot, xhci.ictx_phys);
                xhci.dev_state = XHCI_DEV_ADDRESS;
                kprintf("[XHCI] slot %u enabled, addressing device\n",
                        xhci.dev_slot);
            } else {
                xhci.dev_state = XHCI_DEV_NONE;
            }
        } else if (!xhci.cmd_dbg && ++xhci.enable_ticks > 200) {
            xhci.cmd_dbg = 1;
            volatile xhci_trb_t* er = (volatile xhci_trb_t*)xhci.er_virt;
            : cr_trb0 ctl=%x er_trb0 ctl=%x er_trb1 ctl=%x "
                    "er_deq=%u ccs=%u\n",
                    *(volatile uint32_t*)((uint8_t*)xhci.cr_virt + 12),
                    er[0].control, er[1].control, xhci.er_deq, xhci.er_ccs);
            : er0 st=%x p=%x er1 st=%x p=%x er2 st=%x "
                    "p=%x ctl=%x\n",
                    er[0].status, (uint32_t)er[0].parameter,
                    er[1].status, (uint32_t)er[1].parameter,
                    er[2].status, (uint32_t)er[2].parameter, er[2].control);
            : crcr=%x%x erstba=%x%x erstsz=%x "
                    "erdp=%x%x iman=%x usbsts=%x\n",
                    xhci_op_r32(XHCI_OP_CRCR + 4), xhci_op_r32(XHCI_OP_CRCR),
                    xhci_r32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERSTBA + 4),
                    xhci_r32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERSTBA),
                    xhci_r32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERSTSZ),
                    xhci_r32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERDP + 4),
                    xhci_r32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERDP),
                    xhci_r32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_IMAN),
                    xhci_op_r32(XHCI_OP_USBSTS));
        }
        break;
    case XHCI_DEV_ADDRESS:
        if (xhci.cmd_done) {
            if (xhci.cmd_ok) {
                kmemset((void*)xhci.ictx_virt, 0, PAGE_SIZE);
                *(volatile uint32_t*)(xhci.ictx_virt + 4) = 0x1 | (1u << 3);
                xhci_setup_slot_ctx(xhci.ictx_virt, xhci.dev_port,
                                    (xhci_op_r32(XHCI_OP_PORTSC(
                                        xhci.dev_port)) >> 10) & 0xF);
                xhci_setup_ep1_ctx(xhci.ictx_virt);
                xhci_post_cmd(CR_CONFIGURE_ENDPOINT, xhci.dev_slot, xhci.ictx_phys);
                xhci.dev_state = XHCI_DEV_CONFIG;
                kprintf("[XHCI] device addressed, configuring EP1 IN\n");
            } else {
                xhci.dev_state = XHCI_DEV_NONE;
            }
        } else if (!xhci.cmd_dbg && ++xhci.enable_ticks > 200) {
            xhci.cmd_dbg = 1;
            volatile xhci_trb_t* er = (volatile xhci_trb_t*)xhci.er_virt;
             addr: er_deq=%u ccs=%u er0 st=%x ctl=%x "
                    "er1 st=%x ctl=%x er2 st=%x ctl=%x er3 st=%x ctl=%x\n",
                    xhci.er_deq, xhci.er_ccs,
                    er[0].status, er[0].control,
                    er[1].status, er[1].control,
                    er[2].status, er[2].control,
                    er[3].status, er[3].control);
        }
        break;
    case XHCI_DEV_CONFIG:
        if (xhci.cmd_done) {
            if (xhci.cmd_ok) {
                xhci.dev_state = XHCI_DEV_ENUM;
                xhci.status |= XHCI_ST_CONFIGURED;
                kprintf("[XHCI] EP1 IN configured, enumerating device\n");
            } else {
                xhci.dev_state = XHCI_DEV_NONE;
            }
        }
        break;
    default:
        break;
    }
}

static void xhci_enum_control(void) {
    xhci_ctl_t req;
    static uint64_t devdesc_phys;

    if (xhci.dev_state != XHCI_DEV_ENUM) {
        return;
    }
    if (!devdesc_phys) {
        devdesc_phys = xhci_alloc_page();
        if (!devdesc_phys) {
            return;
        }
    }

    req.bmRequestType = 0x80;
    req.bRequest = 0x06;
    req.wValue = 0x0000;
    req.wIndex = 0x0000;
    req.wLength = 18;
    req.in = 1;
    req.data_phys = devdesc_phys;
    req.data_len = 18;
    xhci_ctl_transfer(&req);
    if (xhci_ctl_wait() != 0) {
        return;
    }

    req.bmRequestType = 0x00;
    req.bRequest = 0x09;
    req.wValue = 0x0001;
    req.wIndex = 0x0000;
    req.wLength = 0;
    req.in = 0;
    req.data_phys = 0;
    req.data_len = 0;
    xhci_ctl_transfer(&req);
    if (xhci_ctl_wait() != 0) {
        return;
    }

    req.bmRequestType = 0x21;
    req.bRequest = 0x0B;
    req.wValue = 0x0000;
    req.wIndex = 0x0000;
    req.wLength = 0;
    req.in = 0;
    req.data_phys = 0;
    req.data_len = 0;
    xhci_ctl_transfer(&req);
    if (xhci_ctl_wait() != 0) {
        return;
    }

    xhci.dev_state = XHCI_DEV_RUN;
    xhci_start_ep1();
    kprintf("[XHCI] USB keyboard ready (slot %u)\n", xhci.dev_slot);
}

static void xhci_service(void) {
    xhci_drain_events();
    xhci_dev_service();
    if (xhci.dev_state == XHCI_DEV_ENUM) {
        xhci_enum_control();
    }
}

static void xhci_poll_thread(void* arg) {
    (void)arg;
    kprintf("[XHCI] poll thread started\n");
    for (;;) {
        xhci_service();
        thread_sleep(5);
    }
}

static void xhci_irq_handler(int_frame_t* frame, void* data) {
    (void)frame;
    (void)data;
    xhci.irq_count++;
}

static void xhci_init_rings(void) {
    uint64_t p;
    uint32_t i;

    xhci.dcbaa_phys = xhci_alloc_page();
    xhci.scratch_arr_phys = xhci_alloc_page();
    xhci.cr_phys = xhci_alloc_page();
    xhci.er_phys = xhci_alloc_page();
    xhci.erst_phys = xhci_alloc_page();
    xhci.ictx_phys = xhci_alloc_page();
    xhci.octx_phys = xhci_alloc_page();
    xhci.ep0_phys = xhci_alloc_page();
    xhci.ep1_phys = xhci_alloc_page();
    if (!xhci.dcbaa_phys || !xhci.scratch_arr_phys || !xhci.cr_phys ||
        !xhci.er_phys || !xhci.erst_phys || !xhci.ictx_phys ||
        !xhci.octx_phys || !xhci.ep0_phys || !xhci.ep1_phys) {
        return;
    }

    xhci.dcbaa_virt = PHYS_TO_VIRT(xhci.dcbaa_phys);
    xhci.cr_virt = PHYS_TO_VIRT(xhci.cr_phys);
    xhci.er_virt = PHYS_TO_VIRT(xhci.er_phys);
    xhci.erst_virt = PHYS_TO_VIRT(xhci.erst_phys);
    xhci.ictx_virt = PHYS_TO_VIRT(xhci.ictx_phys);
    xhci.octx_virt = PHYS_TO_VIRT(xhci.octx_phys);
    xhci.ep0_virt = PHYS_TO_VIRT(xhci.ep0_phys);
    xhci.ep1_virt = PHYS_TO_VIRT(xhci.ep1_phys);

    p = xhci.scratch_arr_phys;
    for (i = 0; i < xhci.nscratch && i < 8; i++) {
        xhci.scratch_phys[i] = xhci_alloc_page();
        if (!xhci.scratch_phys[i]) {
            break;
        }
        *(volatile uint64_t*)(PHYS_TO_VIRT(p) + i * 8) =
            xhci.scratch_phys[i];
    }
    *(volatile uint64_t*)xhci.dcbaa_virt = xhci.scratch_arr_phys;

    xhci.cr_ccs = 1;
    xhci.cr_enq = 0;
    xhci.er_ccs = 1;
    xhci.er_deq = 0;
}

static void xhci_program_hc(void) {
    uint64_t crcr = xhci.cr_phys | XHCI_CRCR_RCS;
    volatile uint32_t* seg = (volatile uint32_t*)xhci.erst_virt;

    seg[0] = (uint32_t)xhci.er_phys;
    seg[1] = (uint32_t)(xhci.er_phys >> 32);
    seg[2] = ER_RING_TRBS;
    seg[3] = 0;

    xhci_op_w32(XHCI_OP_CRCR, (uint32_t)crcr);
    xhci_op_w32(XHCI_OP_CRCR + 4, (uint32_t)(crcr >> 32));

    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERSTSZ, 1);
    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERSTBA, (uint32_t)xhci.erst_phys);
    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERSTBA + 4,
             (uint32_t)(xhci.erst_phys >> 32));
    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERDP + 4, 0);
    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_ERDP,
             (uint32_t)xhci.er_phys | XHCI_ERDP_EHB);

    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_IMAN, XHCI_IMAN_IE);
    xhci_w32(xhci.rtsoff + XHCI_RT_INTR0 + XHCI_RT_IMOD, 0);
}

void xhci_init(void) {
    pci_device_t* d;
    pci_msix_info_t msix;
    uint32_t hcs0, hcs1, hcc1;
    uint64_t bar_phys;
    int i, n = pci_device_count();

    for (i = 0; i < n; i++) {
        d = pci_get_device(i);
        if (d->class_code == PCI_CLASS_SERIAL && d->subclass == PCI_SUBCLASS_USB &&
            d->prog_if == 0x30) {
            xhci.dev = d;
            break;
        }
    }
    if (!xhci.dev) {
        kprintf("[XHCI] no xHCI controller found\n");
        return;
    }

    bar_phys = xhci.dev->bar[0] & ~0xFULL;
    xhci.bar = pci_map_mmio(bar_phys) + (bar_phys & 0xFFF);
    for (i = 1; i < XHCI_MMIO_SIZE / PAGE_SIZE; i++) {
        pci_map_mmio(bar_phys + i * PAGE_SIZE);
    }

    pci_enable_bus_mastering(xhci.dev);

    xhci.opbase = xhci.bar + (xhci_r32(0x00) & 0xFF);

    hcs0 = xhci_r32(XHCI_CAP_HCS0);
    hcs1 = xhci_r32(XHCI_CAP_HCS1);
    hcc1 = xhci_r32(XHCI_CAP_HCC1);
    xhci.maxslots = hcs0 & 0xFF;
    xhci.maxintrs = (hcs0 >> 8) & 0xFF;
    xhci.maxports = (hcs0 >> 24) & 0xFF;
    xhci.nscratch = (hcs1 >> 1) & 0x1F;
    xhci.dboff = xhci_r32(XHCI_CAP_DBOFF);
    xhci.rtsoff = xhci_r32(XHCI_CAP_RTSOFF);

    for (i = 1; i <= (int)xhci.maxports; i++) {
        kprintf("[XHCI] pre-HCRST port %u: portsc=%x\n", i,
                xhci_op_r32(XHCI_OP_PORTSC(i)));
    }

    xhci_op_w32(XHCI_OP_USBCMD, XHCI_USBCMD_HCRST);
    for (i = 0; i < 100000 && (xhci_op_r32(XHCI_OP_USBSTS) & XHCI_USBSTS_CNR);
         i++) {
        xhci_pause();
    }

    xhci_init_rings();

    xhci_op_w32(XHCI_OP_DCBAAP + 4, (uint32_t)(xhci.dcbaa_phys >> 32));
    xhci_op_w32(XHCI_OP_DCBAAP, (uint32_t)xhci.dcbaa_phys);
    xhci_op_w32(XHCI_OP_CONFIG, xhci.maxslots & 0xFF);

    xhci_program_hc();

    if (pci_msix_probe(xhci.dev, &msix) == ERR_OK &&
        pci_msix_enable(xhci.dev, &msix, XHCI_MSIX_VECTOR) == ERR_OK) {
        xhci.status |= XHCI_ST_MSIX;
    }
    hal_irq_register(XHCI_MSIX_IRQ, xhci_irq_handler, NULL);

    xhci_op_w32(XHCI_OP_USBCMD, XHCI_USBCMD_RS | XHCI_USBCMD_INTE);
    for (i = 0; i < 100000 && (xhci_op_r32(XHCI_OP_USBSTS) & XHCI_USBSTS_HCH);
         i++) {
        xhci_pause();
    }

    xhci.status |= XHCI_ST_READY;
    kprintf("[XHCI] controller ready: %u slots %u intrs %u ports "
            "(MSI-X vec %x, CSZ=%u, scr=%u)\n",
            xhci.maxslots, xhci.maxintrs, xhci.maxports,
            XHCI_MSIX_VECTOR, (hcc1 >> 2) & 1, xhci.nscratch);

    for (i = 1; i <= (int)xhci.maxports; i++) {
        kprintf("[XHCI] post-RS port %u: portsc=%x\n", i,
                xhci_op_r32(XHCI_OP_PORTSC(i)));
    }

    {
        thread_t* t = thread_create(xhci_poll_thread, NULL, THREAD_DEF_PRIO,
                                    "xhci-poll");
        if (t) {
            sched_add_thread(t);
        }
    }
}

int xhci_present(void) {
    return xhci.dev != 0;
}

uint32_t xhci_test_status(void) {
    return xhci.status;
}