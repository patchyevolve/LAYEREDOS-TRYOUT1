#ifndef USB_H
#define USB_H

#include <types.h>

/* ---- USB Descriptor Types ---- */
#define USB_DESC_DEVICE         0x01
#define USB_DESC_CONFIGURATION  0x02
#define USB_DESC_STRING         0x03
#define USB_DESC_INTERFACE      0x04
#define USB_DESC_ENDPOINT       0x05
#define USB_DESC_HID            0x21
#define USB_DESC_REPORT         0x22

/* ---- USB Standard Request Codes ---- */
#define USB_REQ_GET_STATUS        0x00
#define USB_REQ_CLEAR_FEATURE     0x01
#define USB_REQ_SET_FEATURE       0x03
#define USB_REQ_SET_ADDRESS       0x05
#define USB_REQ_GET_DESCRIPTOR    0x06
#define USB_REQ_SET_DESCRIPTOR    0x07
#define USB_REQ_GET_CONFIGURATION 0x08
#define USB_REQ_SET_CONFIGURATION 0x09
#define USB_REQ_GET_INTERFACE     0x0A
#define USB_REQ_SET_INTERFACE     0x0B

/* ---- USB Descriptor Structures ---- */

/* Device Descriptor (18 bytes) */
typedef struct {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdUSB;
    uint8_t  bDeviceClass;
    uint8_t  bDeviceSubClass;
    uint8_t  bDeviceProtocol;
    uint8_t  bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t  iManufacturer;
    uint8_t  iProduct;
    uint8_t  iSerialNumber;
    uint8_t  bNumConfigurations;
} __attribute__((packed)) usb_dev_desc_t;

/* Configuration Descriptor (9 bytes header) */
typedef struct {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t wTotalLength;
    uint8_t  bNumInterfaces;
    uint8_t  bConfigurationValue;
    uint8_t  iConfiguration;
    uint8_t  bmAttributes;
    uint8_t  bMaxPower;
} __attribute__((packed)) usb_cfg_desc_t;

/* Interface Descriptor (9 bytes) */
typedef struct {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bInterfaceNumber;
    uint8_t  bAlternateSetting;
    uint8_t  bNumEndpoints;
    uint8_t  bInterfaceClass;
    uint8_t  bInterfaceSubClass;
    uint8_t  bInterfaceProtocol;
    uint8_t  iInterface;
} __attribute__((packed)) usb_if_desc_t;

/* Endpoint Descriptor (7 bytes) */
typedef struct {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bEndpointAddress;
    uint8_t  bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t  bInterval;
} __attribute__((packed)) usb_ep_desc_t;

/* HID Descriptor (9 bytes) */
typedef struct {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdHID;
    uint8_t  bCountryCode;
    uint8_t  bNumDescriptors;
    uint8_t  bDescriptorType2;
    uint16_t wDescriptorLength;
} __attribute__((packed)) usb_hid_desc_t;

/* ---- Setup Packet (8 bytes, USB 1.1 Table 9-3) ---- */
typedef struct {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed)) usb_setup_t;

/* bmRequestType bits */
#define USB_RT_DIR_MASK    0x80
#define USB_RT_DIR_OUT     0x00
#define USB_RT_DIR_IN      0x80
#define USB_RT_TYPE_MASK   0x60
#define USB_RT_TYPE_STD    0x00
#define USB_RT_TYPE_CLASS  0x20
#define USB_RT_TYPE_VENDOR 0x40
#define USB_RT_RCPT_MASK  0x1F
#define USB_RT_RCPT_DEV   0x00
#define USB_RT_RCPT_IF    0x01
#define USB_RT_RCPT_EP    0x02

/* ---- Parsed Endpoint ---- */
typedef struct {
    uint8_t  addr;
    uint8_t  attr;      /* transfer type: 0=control, 1=iso, 2=bulk, 3=interrupt */
    uint16_t maxpkt;
    uint8_t  interval;
    uint8_t  direction; /* 0=OUT, 0x80=IN */
} usb_endpoint_t;

/* ---- Parsed Interface ---- */
typedef struct {
    uint8_t  number;
    uint8_t  class_code;
    uint8_t  subclass;
    uint8_t  protocol;
    uint8_t  num_endpoints;
    usb_endpoint_t endpoints[8];
    /* HID-specific fields (if class=3) */
    uint8_t  has_hid;
    uint16_t report_desc_len;
} usb_interface_t;

/* ---- Parsed Configuration ---- */
typedef struct {
    uint8_t  config_value;
    uint8_t  num_interfaces;
    usb_interface_t interfaces[4];
} usb_config_t;

/* ---- USB Device ---- */
typedef struct {
    uint8_t  address;          /* assigned USB address (1-127) */
    uint8_t  max_packet_size;  /* EP0 max packet size from device descriptor */
    uint16_t vendor_id;
    uint16_t product_id;
    uint8_t  num_configs;
    usb_config_t config;       /* parsed active configuration */
} usb_device_t;

/* ---- USB Core API ---- */
void usb_init(void);
int  usb_enumerate(uint8_t port_speed);

/* ---- Setup packet builder ---- */
static inline void usb_setup_pack(usb_setup_t* s,
                                   uint8_t type, uint8_t req,
                                   uint16_t val, uint16_t idx, uint16_t len) {
    s->bmRequestType = type;
    s->bRequest = req;
    s->wValue = val;
    s->wIndex = idx;
    s->wLength = len;
}

/* ---- Standard control requests ---- */
int usb_get_descriptor(uint8_t addr, uint8_t desc_type, uint8_t desc_idx,
                        uint8_t* buf, uint16_t len);
int usb_set_address(uint8_t addr);
int usb_set_configuration(uint8_t addr, uint8_t config_val);
int usb_set_protocol(uint8_t addr, uint8_t if_num, uint16_t protocol);
int usb_set_idle(uint8_t addr, uint8_t if_num, uint8_t duration, uint8_t report_id);

/* ---- Public accessors ---- */
usb_device_t* usb_get_device(void);

#endif /* USB_H */
