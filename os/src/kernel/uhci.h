#ifndef UHCI_H
#define UHCI_H

#include <types.h>

/* ---- UHCI I/O register offsets (16-bit I/O ports) ---- */
#define UHCI_USBCMD       0x00
#define UHCI_USBSTS       0x02
#define UHCI_USBINTR      0x04
#define UHCI_FRNUM        0x06
#define UHCI_FLBASE       0x08
#define UHCI_SOFMOD       0x0C
#define UHCI_PORTSC1      0x10
#define UHCI_PORTSC2      0x12

/* USBCMD bits */
#define UHCI_CMD_RS        0x0001  /* Run/Stop */
#define UHCI_CMD_GRC       0x0002  /* Global Reset */
#define UHCI_CMD_HCR       0x0004  /* Host Controller Reset */
#define UHCI_CMD_EGSM      0x0008  /* Enter Global Suspend Mode */
#define UHCI_CMD_FGR       0x0010  /* Force Global Resume */
#define UHCI_CMD_SW_DBG    0x0020  /* Software Debug */
#define UHCI_CMD_CF        0x0040  /* Configure Flag */
#define UHCI_CMD_MAXP      0x0080  /* Max Packet (0=32, 1=64) */

/* USBSTS bits */
#define UHCI_STS_HCH       0x0020  /* Host Controller Halted */
#define UHCI_STS_HSE       0x0008  /* Host System Error */
#define UHCI_STS_HCPE      0x0004  /* Host Controller Process Error */
#define UHCI_STS_USBEI     0x0002  /* USB Error Interrupt */
#define UHCI_STS_USBINT    0x0001  /* USB Interrupt */

/* USBINTR bits */
#define UHCI_INTR_TIMEOUT  0x0004  /* Timeout/CRC Error Enable */
#define UHCI_INTR_RESUME   0x0002  /* Resume Enable */
#define UHCI_INTR_IOCE     0x0001  /* Interrupt On Complete Enable */

/* PORTSC bits */
#define UHCI_PORT_CCS      0x0001  /* Current Connect Status */
#define UHCI_PORT_CSC      0x0002  /* Connect Status Change */
#define UHCI_PORT_PE       0x0004  /* Port Enable */
#define UHCI_PORT_PEC      0x0008  /* Port Enable Change */
#define UHCI_PORT_LS       0x0010  /* Line Status (bit 0) */
#define UHCI_PORT_RD       0x0020  /* Resume Detect */
#define UHCI_PORT_PRC      0x0200  /* Port Reset Change */
#define UHCI_PORT_PR       0x0400  /* Port Reset */

/* UHCI Frame List: 1024 entries, each 32 bits */
#define UHCI_FRAME_LIST_SIZE  1024
#define UHCI_FRAME_LIST_MASK  0x3FF

/* Link pointer: bit 0 = terminate, bit 1 = QH select */
#define UHCI_LINK_TERMINATE   0x00000001
#define UHCI_LINK_QH          0x00000002

/* ---- Transfer Descriptor (16 bytes, 16-byte aligned) ---- */
typedef struct uhci_td {
    uint32_t link;      /* physical addr of next TD/QH, or terminate */
    uint32_t status;    /* transfer status */
    uint32_t token;     /* device addr, endpoint, PID, length */
    uint32_t buffer;    /* physical addr of data buffer */
} __attribute__((aligned(16))) uhci_td_t;

/* TD link bits */
#define TD_LINK_ADDR_MASK   0xFFFFFFF0u
#define TD_LINK_QH          0x00000002u
#define TD_LINK_TERMINATE   0x00000001u

/* TD status bits (DWORD 1) */
#define TD_STATUS_ACT       0x00800000u  /* bit 23: Active */
#define TD_STATUS_IOC       0x00100000u  /* bit 20: Interrupt on Complete */
#define TD_STATUS_ISO       0x00080000u  /* bit 19: Isochronous */
#define TD_STATUS_LS        0x00040000u  /* bit 18: Low-Speed */
#define TD_STATUS_SPD       0x00020000u  /* bit 17: Short Packet Detect */
#define TD_STATUS_CERR_MASK 0x03000000u  /* bits 25:24: Error Count */
#define TD_STATUS_ERR_SHIFT 24
#define TD_STATUS_ERR_MAX   3
/* Error bits (when Active clears and one of these is set) */
#define TD_STATUS_STALL     0x40000000u  /* bit 30 */
#define TD_STATUS_DBUFERR   0x20000000u  /* bit 29 */
#define TD_STATUS_BABBLE    0x10000000u  /* bit 28 */
#define TD_STATUS_NAK       0x08000000u  /* bit 27 */
#define TD_STATUS_CRC_TOUT  0x04000000u  /* bit 26 */
#define TD_STATUS_BITSTUFF  0x02000000u  /* bit 25 */

/* TD token bits (DWORD 2) */
#define TD_TOKEN_MAXLEN_MASK  0xFFE00000u /* bits 31:21: max length - 1 */
#define TD_TOKEN_MAXLEN_SHIFT 21
#define TD_TOKEN_DATA_TOGGLE  0x00080000u /* bit 19 */
#define TD_TOKEN_ENDPOINT     0x00078000u /* bits 18:15 */
#define TD_TOKEN_EP_SHIFT     15
#define TD_TOKEN_ADDRESS      0x00007F00u /* bits 14:8 */
#define TD_TOKEN_ADDR_SHIFT   8
#define TD_TOKEN_PID          0x000000FFu /* bits 7:0 */

/* USB PIDs */
#define PID_SETUP   0x2D  /* SETUP token: 0b00101101 */
#define PID_OUT     0xE1  /* OUT token:   0b11100001 */
#define PID_IN      0x69  /* IN token:    0b01101001 */

/* Special max-length encodings */
#define TD_MAXLEN_ZERO  0x7FF7u  /* for zero-length status phase */

/* ---- Queue Head (16 bytes, 16-byte aligned) ---- */
typedef struct uhci_qh {
    uint32_t link;      /* physical addr of next QH/TD, or terminate */
    uint32_t element;   /* physical addr of first TD in queue, or terminate */
} __attribute__((aligned(16))) uhci_qh_t;

/* ---- UHCI state ---- */
typedef struct uhci_state {
    /* PCI info */
    uint16_t io_base;       /* I/O port base address */
    uint8_t  irq_line;      /* PCI IRQ line */

    /* Frame list (4KB, DMA) */
    uint32_t  fl_phys;      /* physical address */
    uint32_t* fl_virt;      /* virtual address */

    /* Control QH + TDs for control transfers (1 DMA page) */
    uint32_t  ctrl_buf_phys;
    uint8_t*  ctrl_buf_virt;

    /* Root hub QH — linked into frame list */
    uhci_qh_t* rh_qh;     /* points into ctrl_buf */

    /* Control TDs — carved from ctrl_buf */
    uhci_td_t* setup_td;
    uhci_td_t* data_td;
    uhci_td_t* status_td;

    /* Interrupt IN QH + TDs for HID keyboard (separate DMA page) */
    uint32_t  int_buf_phys;
    uint8_t*  int_buf_virt;

    uhci_qh_t* int_qh;
    uhci_td_t* int_tds[4]; /* ring of interrupt IN TDs */
    uint32_t   int_buf_phys_page; /* data buffer for interrupt IN */

    /* Root port info */
    int   port_connected;
    int   port_speed;       /* 0 = full-speed, 1 = low-speed */
    uint16_t port_sc_saved;

    /* Status */
    int   initialized;
    int   controller_started;
} uhci_state_t;

/* ---- API ---- */
void uhci_init(void);
int  uhci_present(void);

/* USB core interface: control transfer (blocking, with timeout) */
int  uhci_control_transfer(uint8_t addr, uint8_t ep,
                           uint8_t* setup, uint16_t setup_len,
                           uint8_t* data, uint16_t data_len,
                           int inbound, uint32_t timeout_ms);

/* USB core interface: submit interrupt IN transfer */
int  uhci_interrupt_in(uint8_t addr, uint8_t ep,
                       uint8_t* data, uint16_t len,
                       uint32_t timeout_ms);

#endif /* UHCI_H */
