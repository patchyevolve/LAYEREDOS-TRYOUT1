#include "kernel.h"
#include "usb.h"
#include "uhci.h"

/* ---- Global USB device state ---- */
static usb_device_t usb_dev;

/* ---- Internal helpers ---- */
static int usb_do_control(uint8_t addr, usb_setup_t* setup,
                           uint8_t* data, uint16_t data_len) {
    int inbound = (setup->bmRequestType & USB_RT_DIR_IN) != 0;
    return uhci_control_transfer(addr, 0, (uint8_t*)setup, 8,
                                  data, data_len, inbound, 500);
}

/* ---- Standard USB requests ---- */

int usb_get_descriptor(uint8_t addr, uint8_t desc_type, uint8_t desc_idx,
                        uint8_t* buf, uint16_t len) {
    usb_setup_t setup;
    usb_setup_pack(&setup, USB_RT_DIR_IN | USB_RT_TYPE_STD | USB_RT_RCPT_DEV,
                   USB_REQ_GET_DESCRIPTOR,
                   ((uint16_t)desc_type << 8) | desc_idx, 0, len);
    return usb_do_control(addr, &setup, buf, len);
}

int usb_set_address(uint8_t addr) {
    usb_setup_t setup;
    usb_setup_pack(&setup, USB_RT_DIR_OUT | USB_RT_TYPE_STD | USB_RT_RCPT_DEV,
                   USB_REQ_SET_ADDRESS, addr, 0, 0);
    return usb_do_control(0, &setup, 0, 0);
}

int usb_set_configuration(uint8_t addr, uint8_t config_val) {
    usb_setup_t setup;
    usb_setup_pack(&setup, USB_RT_DIR_OUT | USB_RT_TYPE_STD | USB_RT_RCPT_DEV,
                   USB_REQ_SET_CONFIGURATION, config_val, 0, 0);
    return usb_do_control(addr, &setup, 0, 0);
}

int usb_set_protocol(uint8_t addr, uint8_t if_num, uint16_t protocol) {
    usb_setup_t setup;
    usb_setup_pack(&setup, USB_RT_DIR_OUT | USB_RT_TYPE_CLASS | USB_RT_RCPT_IF,
                   0x0B /* SET_PROTOCOL */, protocol, if_num, 0);
    return usb_do_control(addr, &setup, 0, 0);
}

int usb_set_idle(uint8_t addr, uint8_t if_num, uint8_t duration, uint8_t report_id) {
    usb_setup_t setup;
    usb_setup_pack(&setup, USB_RT_DIR_OUT | USB_RT_TYPE_CLASS | USB_RT_RCPT_IF,
                   0x0A /* SET_IDLE */,
                   ((uint16_t)duration << 8) | report_id, if_num, 0);
    return usb_do_control(addr, &setup, 0, 0);
}

/* ---- Descriptor parsing ---- */

static int usb_parse_config(uint8_t* raw, uint16_t total_len,
                             usb_config_t* cfg) {
    uint16_t offset = 0;
    int if_num = -1;
    uint8_t ep_idx[4] = {0, 0, 0, 0};  /* running endpoint index per interface */

    kmemset(cfg, 0, sizeof(*cfg));

    while (offset + 2 <= total_len) {
        uint8_t bLength = raw[offset];
        uint8_t bType   = raw[offset + 1];

        if (bLength < 2 || offset + bLength > total_len)
            break;

        switch (bType) {
        case USB_DESC_CONFIGURATION: {
            usb_cfg_desc_t* cd = (usb_cfg_desc_t*)(raw + offset);
            cfg->config_value = cd->bConfigurationValue;
            cfg->num_interfaces = cd->bNumInterfaces;
            break;
        }
        case USB_DESC_INTERFACE: {
            usb_if_desc_t* id = (usb_if_desc_t*)(raw + offset);
            if (id->bInterfaceNumber < 4) {
                if_num = id->bInterfaceNumber;
                cfg->interfaces[if_num].number = id->bInterfaceNumber;
                cfg->interfaces[if_num].class_code = id->bInterfaceClass;
                cfg->interfaces[if_num].subclass = id->bInterfaceSubClass;
                cfg->interfaces[if_num].protocol = id->bInterfaceProtocol;
                cfg->interfaces[if_num].num_endpoints = id->bNumEndpoints;
            }
            break;
        }
        case USB_DESC_ENDPOINT: {
            usb_ep_desc_t* ed = (usb_ep_desc_t*)(raw + offset);
            if (if_num >= 0 && if_num < 4) {
                usb_interface_t* iface = &cfg->interfaces[if_num];
                if (ep_idx[if_num] < 8) {
                    usb_endpoint_t* ep = &iface->endpoints[ep_idx[if_num]++];
                    ep->addr   = ed->bEndpointAddress & 0x0F;
                    ep->direction = ed->bEndpointAddress & 0x80;
                    ep->attr   = ed->bmAttributes & 0x03;
                    ep->maxpkt = ed->wMaxPacketSize;
                    ep->interval = ed->bInterval;
                }
            }
            break;
        }
        case USB_DESC_HID: {
            usb_hid_desc_t* hd = (usb_hid_desc_t*)(raw + offset);
            if (if_num >= 0 && if_num < 4) {
                cfg->interfaces[if_num].has_hid = 1;
                cfg->interfaces[if_num].report_desc_len = hd->wDescriptorLength;
            }
            break;
        }
        default:
            break;
        }

        offset += bLength;
    }

    return 0;
}

/* ---- Enumeration ---- */

void usb_init(void) {
    kmemset(&usb_dev, 0, sizeof(usb_dev));
}

int usb_enumerate(uint8_t port_speed) {
    uint8_t buf[64];
    usb_dev_desc_t* devdesc;
    int retry;
    int rc;

    kprintf("[USB] starting enumeration\n");

    /* Step 1: GET_DESCRIPTOR(Device, 8 bytes) at address 0 to learn maxpkt */
    for (retry = 0; retry < 3; retry++) {
        kmemset(buf, 0, 8);
        rc = usb_get_descriptor(0, USB_DESC_DEVICE, 0, buf, 8);
        if (rc == 0) break;
        kprintf("[USB] GET_DESCRIPTOR(dev,8) attempt %d failed\n", retry + 1);
    }
    if (rc != 0) {
        kprintf("[USB] failed to get device descriptor\n");
        return -1;
    }

    devdesc = (usb_dev_desc_t*)buf;
    usb_dev.max_packet_size = devdesc->bMaxPacketSize0;
    usb_dev.vendor_id = devdesc->idVendor;
    usb_dev.product_id = devdesc->idProduct;
    kprintf("[USB] device: VID=%04x PID=%04x maxpkt=%u class=%u\n",
            devdesc->idVendor, devdesc->idProduct,
            devdesc->bMaxPacketSize0, devdesc->bDeviceClass);

    /* Step 2: SET_ADDRESS */
    rc = usb_set_address(1);
    if (rc != 0) {
        kprintf("[USB] SET_ADDRESS failed\n");
        return -1;
    }
    usb_dev.address = 1;
    kprintf("[USB] assigned address 1\n");

    /* Step 3: GET_DESCRIPTOR(Device) with correct maxpkt */
    kmemset(buf, 0, sizeof(buf));
    rc = usb_get_descriptor(1, USB_DESC_DEVICE, 0, buf, 18);
    if (rc != 0) {
        kprintf("[USB] GET_DESCRIPTOR(dev,18) failed\n");
        return -1;
    }
    devdesc = (usb_dev_desc_t*)buf;
    usb_dev.max_packet_size = devdesc->bMaxPacketSize0;
    usb_dev.num_configs = devdesc->bNumConfigurations;
    kprintf("[USB] device descriptor: maxpkt=%u configs=%u\n",
            devdesc->bMaxPacketSize0, devdesc->bNumConfigurations);

    /* Step 4: GET_DESCRIPTOR(Configuration) */
    kmemset(buf, 0, sizeof(buf));
    rc = usb_get_descriptor(1, USB_DESC_CONFIGURATION, 0, buf, sizeof(buf));
    if (rc != 0) {
        kprintf("[USB] GET_DESCRIPTOR(config) failed\n");
        return -1;
    }
    usb_cfg_desc_t* cfgdesc = (usb_cfg_desc_t*)buf;
    kprintf("[USB] config descriptor: total=%u ifaces=%u\n",
            cfgdesc->wTotalLength, cfgdesc->bNumInterfaces);

    /* Parse the full configuration descriptor tree */
    rc = usb_parse_config(buf, cfgdesc->wTotalLength, &usb_dev.config);
    if (rc != 0) {
        kprintf("[USB] config parse failed\n");
        return -1;
    }
    kprintf("[USB] parsed %u interfaces\n", usb_dev.config.num_interfaces);

    /* Log found interfaces */
    for (int i = 0; i < usb_dev.config.num_interfaces; i++) {
        usb_interface_t* iface = &usb_dev.config.interfaces[i];
        kprintf("[USB]   iface %u: class=%u subclass=%u proto=%u eps=%u hid=%u\n",
                iface->number, iface->class_code, iface->subclass,
                iface->protocol, iface->num_endpoints, iface->has_hid);
        for (int j = 0; j < iface->num_endpoints; j++) {
            usb_endpoint_t* ep = &iface->endpoints[j];
            kprintf("[USB]     ep%u: addr=%u %s maxpkt=%u interval=%u\n",
                    j, ep->addr, ep->direction ? "IN" : "OUT",
                    ep->maxpkt, ep->interval);
        }
    }

    /* Step 5: SET_CONFIGURATION */
    rc = usb_set_configuration(1, usb_dev.config.config_value);
    if (rc != 0) {
        kprintf("[USB] SET_CONFIGURATION(%u) failed\n",
                usb_dev.config.config_value);
        return -1;
    }
    kprintf("[USB] configuration %u set\n", usb_dev.config.config_value);

    kprintf("[USB] enumeration complete\n");
    return 0;
}

/* ---- Public accessors ---- */
usb_device_t* usb_get_device(void) { return &usb_dev; }
