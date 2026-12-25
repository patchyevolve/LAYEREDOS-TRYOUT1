#include "kernel.h"
#include "usb_hid.h"
#include "usb.h"
#include "uhci.h"
#include "keyboard.h"
#include "sched.h"

/* ---- State ---- */
static int hid_active = 0;
static uint8_t hid_ep_addr = 0;      /* interrupt IN endpoint address */
static uint16_t hid_ep_maxpkt = 0;
static uint8_t hid_if_num = 0;
static uint8_t prev_keys[6];

/* ---- HID keycode → ASCII mapping (boot protocol) ---- */
static const char hid_to_ascii[256] = {
    [0x00] = 0,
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
    [0x28] = '\n',  /* Enter */
    [0x29] = 27,    /* Escape */
    [0x2A] = '\b',  /* Backspace */
    [0x2B] = '\t',  /* Tab */
    [0x2C] = ' ',   /* Space */
    [0x2D] = '-', [0x2E] = '=', [0x2F] = '[',
    [0x30] = ']', [0x31] = '\\', [0x33] = ';',
    [0x34] = '\'', [0x35] = '`', [0x36] = ',', [0x37] = '.',
    [0x38] = '/',
};

static const char hid_shift_ascii[256] = {
    [0x1E] = '!', [0x1F] = '@', [0x20] = '#', [0x21] = '$',
    [0x22] = '%', [0x23] = '^', [0x24] = '&', [0x25] = '*',
    [0x26] = '(', [0x27] = ')',
    [0x2D] = '_', [0x2E] = '+', [0x2F] = '{', [0x30] = '}',
    [0x31] = '|', [0x33] = ':', [0x34] = '"', [0x35] = '~',
    [0x36] = '<', [0x37] = '>', [0x38] = '?',
};

/* ---- Parse a boot keyboard report ---- */
static void hid_parse_report(const usb_hid_boot_report_t* rep) {
    int shift = (rep->modifiers & USB_HID_MOD_LSHIFT) ||
                (rep->modifiers & USB_HID_MOD_RSHIFT);
    int ctrl  = (rep->modifiers & USB_HID_MOD_LCTRL) ||
                (rep->modifiers & USB_HID_MOD_RCTRL);
    int i, j;

    /* Detect newly released keys */
    for (i = 0; i < 6; i++) {
        if (prev_keys[i] == 0) continue;
        int still_pressed = 0;
        for (j = 0; j < 6; j++) {
            if (rep->keys[j] == prev_keys[i]) {
                still_pressed = 1;
                break;
            }
        }
        /* Key was released — we don't generate events on release (matching PS/2 behavior) */
        (void)still_pressed;
    }

    /* Detect newly pressed keys */
    for (i = 0; i < 6; i++) {
        uint8_t k = rep->keys[i];
        if (k == 0) continue;

        /* Skip if key was already pressed in previous report (auto-repeat handled by hardware) */
        int was_pressed = 0;
        for (j = 0; j < 6; j++) {
            if (prev_keys[j] == k) {
                was_pressed = 1;
                break;
            }
        }
        if (was_pressed) continue;

        char c = 0;
        if (ctrl && k == 0x04) {         /* Ctrl+A → 1 */
            c = 1;
        } else if (ctrl && k == 0x16) {  /* Ctrl+V → ignored */
            continue;
        } else if (shift) {
            c = hid_shift_ascii[k];
            if (!c && k >= 0x04 && k <= 0x1D)
                c = (char)(hid_to_ascii[k] - 32);  /* uppercase */
        } else {
            c = hid_to_ascii[k];
        }

        if (c) {
            keyboard_push_char(c);
        }
    }

    kmemcpy((void*)prev_keys, rep->keys, 6);
}

/* ---- Public API ---- */

void usb_hid_init(void) {
    kmemset((void*)prev_keys, 0, sizeof(prev_keys));
    hid_active = 0;
}

int usb_hid_keyboard_start(void) {
    usb_device_t* dev = usb_get_device();
    usb_config_t* cfg = &dev->config;
    int i, j, rc;

    /* Find HID boot keyboard interface */
    for (i = 0; i < cfg->num_interfaces; i++) {
        usb_interface_t* iface = &cfg->interfaces[i];
        /* HID Keyboard: class=3 (HID), subclass=1 (Boot), protocol=1 (Keyboard) */
        if (iface->class_code == 3 && iface->subclass == 1 && iface->protocol == 1) {
            kprintf("[USB-HID] found boot keyboard on interface %u\n",
                    iface->number);

            /* Find interrupt IN endpoint */
            for (j = 0; j < iface->num_endpoints; j++) {
                usb_endpoint_t* ep = &iface->endpoints[j];
                if (ep->direction == 0x80 && ep->attr == 3) {
                    hid_ep_addr = ep->addr;
                    hid_ep_maxpkt = ep->maxpkt;
                    hid_if_num = iface->number;
                    kprintf("[USB-HID] endpoint: addr=%u maxpkt=%u interval=%u\n",
                            ep->addr, ep->maxpkt, ep->interval);
                    break;
                }
            }

            if (hid_ep_addr == 0) {
                kprintf("[USB-HID] no interrupt IN endpoint found\n");
                return -1;
            }

            /* SET_PROTOCOL(Boot) */
            rc = usb_set_protocol(dev->address, hid_if_num, 0);
            if (rc != 0) {
                kprintf("[USB-HID] SET_PROTOCOL failed\n");
                return -1;
            }

            /* SET_IDLE(0) — infinite idle, report on change */
            rc = usb_set_idle(dev->address, hid_if_num, 0, 0);
            if (rc != 0) {
                kprintf("[USB-HID] SET_IDLE failed (non-fatal)\n");
                /* Continue anyway — some devices don't need this */
            }

            hid_active = 1;
            kprintf("[USB-HID] keyboard configured\n");
            return 0;
        }
    }

    kprintf("[USB-HID] no boot keyboard interface found\n");
    return -1;
}

void usb_hid_poll(void) {
    usb_hid_boot_report_t report;
    int rc;

    if (!hid_active) return;

    rc = uhci_interrupt_in(usb_get_device()->address, hid_ep_addr,
                            (uint8_t*)&report, sizeof(report), 100);
    if (rc >= (int)sizeof(usb_hid_boot_report_t)) {
        hid_parse_report(&report);
    }
}

void usb_hid_poll_thread(void* arg) {
    (void)arg;
    while (1) {
        usb_hid_poll();
        thread_sleep(10);  /* poll every 10ms */
    }
}
