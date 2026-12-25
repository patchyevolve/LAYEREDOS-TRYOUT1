#ifndef USB_HID_H
#define USB_HID_H

#include <types.h>

/* USB HID Boot Protocol Keyboard Report (8 bytes) */
typedef struct {
    uint8_t modifiers;   /* modifier keys bitmask */
    uint8_t reserved;    /* reserved byte */
    uint8_t keys[6];     /* up to 6 simultaneous keys */
} __attribute__((packed)) usb_hid_boot_report_t;

/* Modifier key bits */
#define USB_HID_MOD_LCTRL   0x01
#define USB_HID_MOD_LSHIFT  0x02
#define USB_HID_MOD_LALT    0x04
#define USB_HID_MOD_LGUI    0x08
#define USB_HID_MOD_RCTRL   0x10
#define USB_HID_MOD_RSHIFT  0x20
#define USB_HID_MOD_RALT    0x40
#define USB_HID_MOD_RGUI    0x80

/* USB HID Boot Protocol keycodes (usage table subset) */
/* 0x00 = no key, 0x04-0x1D = a-z, 0x1E-0x27 = 1-9,0, etc. */

/* API */
void usb_hid_init(void);
int  usb_hid_keyboard_start(void);
void usb_hid_poll(void);  /* called periodically to check for reports */

#endif /* USB_HID_H */
