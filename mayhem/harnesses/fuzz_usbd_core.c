/* Fuzz libusb_stm32's USB device core (src/usbd_core.c) through its one entry point, usbd_poll(),
 * with a mock hardware driver (mock_driver.h) replaying host traffic from the input.
 *
 * The first 4 bytes pick the device configuration the application would pass to usbd_init():
 *   b0: EP0 size (8/16/32/64)      b1: control buffer size, 28..280 bytes (heap, so ASan sees overruns)
 *   b2: bit0 = USBD_HW_ADDRFST     b3: behaviour of the class/vendor control callback
 * The rest is the event stream described in mock_driver.h.
 *
 * The control buffer is at least 8 + 18 bytes: the serial-number GET_DESCRIPTOR path writes the
 * driver's 18-byte string descriptor into req->data unconditionally (every real driver does), so a
 * smaller buffer is an application misconfiguration, not a stack bug.
 *
 * State: everything (device struct, buffer, mock, callback state) is reset per input.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "mock_driver.h"
#include "usb_std.h"

static const struct usbd_driver fuzz_drv = MOCK_DRIVER_INIT;

static usbd_device dev;
static uint8_t policy;
static uint8_t ep1_buf[64];
static uint32_t completions;

static const struct usb_device_descriptor device_desc = {
    .bLength = sizeof(struct usb_device_descriptor),
    .bDescriptorType = USB_DTYPE_DEVICE,
    .bcdUSB = VERSION_BCD(2, 0, 0),
    .bMaxPacketSize0 = 8,
    .idVendor = 0x1209,
    .idProduct = 0x0001,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = INTSERIALNO_DESCRIPTOR,
    .bNumConfigurations = 2,
};

struct fuzz_config {
    struct usb_config_descriptor config;
    struct usb_interface_descriptor intf;
    struct usb_endpoint_descriptor ep_out;
    struct usb_endpoint_descriptor ep_in;
} __attribute__((packed));

static const struct fuzz_config config_desc = {
    .config = {
        .bLength = sizeof(struct usb_config_descriptor),
        .bDescriptorType = USB_DTYPE_CONFIGURATION,
        .wTotalLength = sizeof(struct fuzz_config),
        .bNumInterfaces = 1,
        .bConfigurationValue = 1,
        .bmAttributes = USB_CFG_ATTR_RESERVED,
        .bMaxPower = USB_CFG_POWER_MA(100),
    },
    .intf = {
        .bLength = sizeof(struct usb_interface_descriptor),
        .bDescriptorType = USB_DTYPE_INTERFACE,
        .bNumEndpoints = 2,
        .bInterfaceClass = USB_CLASS_VENDOR,
    },
    .ep_out = {
        .bLength = sizeof(struct usb_endpoint_descriptor),
        .bDescriptorType = USB_DTYPE_ENDPOINT,
        .bEndpointAddress = 0x01,
        .bmAttributes = USB_EPTYPE_BULK,
        .wMaxPacketSize = 64,
    },
    .ep_in = {
        .bLength = sizeof(struct usb_endpoint_descriptor),
        .bDescriptorType = USB_DTYPE_ENDPOINT,
        .bEndpointAddress = 0x81,
        .bmAttributes = USB_EPTYPE_BULK,
        .wMaxPacketSize = 64,
    },
};

static const struct usb_string_descriptor lang_desc = USB_ARRAY_DESC(USB_LANGID_ENG_US);
static const struct usb_string_descriptor manuf_desc = USB_STRING_DESC("libusb_stm32 fuzz");
/* 31 UTF-16 chars + 2 header bytes = 64: a multiple of every EP0 size, exercising the ZLP rule. */
static const struct usb_string_descriptor prod_desc = USB_STRING_DESC("0123456789abcdefghijklmnopqrstu");
static const struct usb_string_descriptor *const strings[] = {&lang_desc, &manuf_desc, &prod_desc};

static usbd_respond fuzz_getdesc(usbd_ctlreq *req, void **address, uint16_t *length) {
    const uint8_t dtype = req->wValue >> 8;
    const uint8_t dnumber = req->wValue & 0xFF;
    const void *desc;
    uint16_t len;
    switch (dtype) {
    case USB_DTYPE_DEVICE:
        desc = &device_desc;
        len = sizeof device_desc;
        break;
    case USB_DTYPE_CONFIGURATION:
        desc = &config_desc;
        len = sizeof config_desc;
        break;
    case USB_DTYPE_STRING:
        if (dnumber >= sizeof strings / sizeof strings[0]) return usbd_fail;
        desc = strings[dnumber];
        len = strings[dnumber]->bLength;
        break;
    default:
        return usbd_fail;
    }
    *address = (void *)desc;
    *length = len;
    return usbd_ack;
}

static void fuzz_complete(usbd_device *d, usbd_ctlreq *req) {
    (void)d;
    completions += req->bRequest;
}

/* Class/vendor requests. policy bit 0 forces every request through to the standard handlers. */
static usbd_respond fuzz_control(usbd_device *d, usbd_ctlreq *req, usbd_rqc_callback *callback) {
    if (policy & 1) return usbd_fail;
    if ((req->bmRequestType & USB_REQ_TYPE) == USB_REQ_STANDARD) return usbd_fail;
    switch (req->bRequest) {
    case 0x01: /* IN: fill as much of the control buffer as the core offers */
        if (!(req->bmRequestType & USB_REQ_DEVTOHOST)) return usbd_fail;
        for (uint16_t i = 0; i < d->status.data_count && i < req->wLength; i++) req->data[i] = (uint8_t)i;
        if (req->wLength < d->status.data_count) d->status.data_count = req->wLength;
        return usbd_ack;
    case 0x02: { /* OUT: consume the DATA OUT stage the core reassembled */
        /* usbd_process_eprx only bounds wLength by the buffer (and only receives a DATA stage) for
         * host-to-device requests, so only those carry wLength bytes of payload. */
        if (req->bmRequestType & USB_REQ_DEVTOHOST) return usbd_fail;
        uint32_t sum = 0;
        for (uint16_t i = 0; i < req->wLength; i++) sum += req->data[i];
        ep1_buf[0] = (uint8_t)sum;
        if (policy & 2) *callback = fuzz_complete;
        return usbd_ack;
    }
    case 0x03: /* IN from a static table */
        d->status.data_ptr = (void *)&config_desc;
        d->status.data_count = sizeof config_desc;
        return usbd_ack;
    case 0x04:
        return (policy & 4) ? usbd_nak : usbd_ack;
    default:
        return usbd_fail;
    }
}

static void fuzz_ep1(usbd_device *d, uint8_t event, uint8_t ep) {
    if (event == usbd_evt_eprx) {
        int32_t n = usbd_ep_read(d, ep, ep1_buf, sizeof ep1_buf);
        if (n > 0) usbd_ep_write(d, 0x81, ep1_buf, (uint16_t)n);
    } else {
        usbd_ep_write(d, ep, ep1_buf, 8);
    }
}

static void fuzz_event(usbd_device *d, uint8_t event, uint8_t ep) {
    (void)d; (void)ep;
    completions ^= event;
}

static usbd_respond fuzz_setconf(usbd_device *d, uint8_t cfg) {
    switch (cfg) {
    case 0:
        usbd_ep_deconfig(d, 0x01);
        usbd_ep_deconfig(d, 0x81);
        usbd_reg_endpoint(d, 0x01, 0);
        return usbd_ack;
    case 1:
        usbd_ep_config(d, 0x01, USB_EPTYPE_BULK, 64);
        usbd_ep_config(d, 0x81, USB_EPTYPE_BULK, 64);
        usbd_reg_endpoint(d, 0x01, fuzz_ep1);
        return usbd_ack;
    case 2:
        return (policy & 8) ? usbd_ack : usbd_fail;
    default:
        return usbd_fail;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 4) return 0;
    const uint8_t ep0size = (uint8_t)(8u << (data[0] & 3));
    const uint16_t bsize = (uint16_t)(28 + 4 * (data[1] % 64));
    const uint32_t hwinfo = USBD_HW_ENABLED | USBD_HW_SPEED_FS | ((data[2] & 1) ? USBD_HW_ADDRFST : 0);
    policy = data[3];
    completions = 0;
    memset(ep1_buf, 0, sizeof ep1_buf);

    uint32_t *buf = malloc(bsize);
    if (!buf) return 0;
    memset(buf, 0, bsize);
    memset(&dev, 0, sizeof dev);
    mock_reset(data + 4, size - 4, hwinfo);

    usbd_init(&dev, &fuzz_drv, ep0size, buf, bsize);
    usbd_reg_config(&dev, fuzz_setconf);
    usbd_reg_control(&dev, fuzz_control);
    usbd_reg_descr(&dev, fuzz_getdesc);
    if (policy & 0x10) usbd_reg_event(&dev, usbd_evt_sof, fuzz_event);
    if (policy & 0x20) usbd_reg_event(&dev, usbd_evt_susp, fuzz_event);
    usbd_enable(&dev, true);
    usbd_connect(&dev, true);

    while (mock_pending()) usbd_poll(&dev);

    free(buf);
    return 0;
}
