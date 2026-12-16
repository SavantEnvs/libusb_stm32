/* Mock `struct usbd_driver` for host-side fuzzing of libusb_stm32's portable core (src/usbd_core.c).
 *
 * The real STM32 drivers turn USB peripheral registers into usbd_poll() events and copy packets out of
 * the RX FIFO in ep_read(). This mock does the same from a byte stream, so everything the USB host
 * controls (SETUP packets, control DATA OUT stages, bulk/interrupt OUT packets, IN completions) comes
 * from the fuzzer. Record format, repeated until the input ends:
 *
 *   evt  ep  [len payload...]
 *
 *   evt % 8 picks the event (usbd_evt_reset .. usbd_evt_error).
 *   epsetup: SETUP on EP0 (hardware only reports SETUP on a control endpoint); payload is 8 bytes.
 *   eprx:    OUT packet on endpoint (ep & 7); len % 65 bytes follow (64 = full-speed max packet).
 *   eptx:    IN completion on endpoint (ep & 7) | 0x80.
 *   other events carry ep & 0x87 and no payload.
 *
 * ep_read() honours blen and returns -1 when no packet is pending, like usbd_stm32f429_otgfs.c's.
 * ep_write() reads every byte it is given so ASan checks the core's IN data pointers.
 */
#ifndef MAYHEM_MOCK_DRIVER_H
#define MAYHEM_MOCK_DRIVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "usb.h"

static const uint8_t *mock_in;
static size_t mock_n, mock_pos;
static uint8_t mock_pkt[64];
static int mock_plen = -1;
static uint8_t mock_pep;
static uint32_t mock_hwinfo = USBD_HW_ENABLED | USBD_HW_SPEED_FS;
static uint8_t mock_sink[1024];
static uint32_t mock_written;

/* Optional observers (used by the functional test, NULL in the fuzzers). */
static void (*mock_on_write)(uint8_t ep, const void *buf, uint16_t blen);
static void (*mock_on_setaddr)(uint8_t addr);
static void (*mock_on_stall)(uint8_t ep, bool stall);
static void (*mock_on_config)(uint8_t ep, uint8_t type, uint16_t size);

static void mock_reset(const uint8_t *data, size_t size, uint32_t hwinfo) {
    mock_in = data;
    mock_n = size;
    mock_pos = 0;
    mock_plen = -1;
    mock_pep = 0;
    mock_hwinfo = hwinfo;
    mock_written = 0;
}

static int mock_pending(void) { return mock_pos + 2 <= mock_n; }

static uint32_t mock_getinfo(void) { return mock_hwinfo; }
static void mock_enable(bool enable) { (void)enable; }
static uint8_t mock_connect(bool connect) { (void)connect; return usbd_lane_sdp; }
static void mock_setaddr(uint8_t addr) { if (mock_on_setaddr) mock_on_setaddr(addr); }
static bool mock_ep_config(uint8_t ep, uint8_t type, uint16_t size) {
    if (mock_on_config) mock_on_config(ep, type, size);
    return true;
}
static void mock_ep_deconfig(uint8_t ep) { (void)ep; }

static int32_t mock_ep_read(uint8_t ep, void *buf, uint16_t blen) {
    if (mock_plen < 0 || (ep & 0x7F) != mock_pep) return -1;
    int l = mock_plen < blen ? mock_plen : blen;
    if (l > 0) memcpy(buf, mock_pkt, (size_t)l);
    mock_plen = -1;
    return l;
}

static int32_t mock_ep_write(uint8_t ep, const void *buf, uint16_t blen) {
    const uint8_t *p = buf;
    for (uint32_t i = 0; i < blen; i++) mock_sink[(mock_written + i) % sizeof mock_sink] = p[i];
    mock_written += blen;
    if (mock_on_write) mock_on_write(ep, buf, blen);
    return blen;
}

static void mock_ep_setstall(uint8_t ep, bool stall) { if (mock_on_stall) mock_on_stall(ep, stall); }
static bool mock_ep_isstalled(uint8_t ep) { (void)ep; return false; }

static void mock_poll(usbd_device *dev, usbd_evt_callback cb) {
    if (!mock_pending()) return;
    uint8_t evt = mock_in[mock_pos++] % usbd_evt_count;
    uint8_t ep = mock_in[mock_pos++];
    mock_plen = -1;
    switch (evt) {
    case usbd_evt_epsetup: {
        ep = 0;
        size_t l = 8;
        if (l > mock_n - mock_pos) l = mock_n - mock_pos;
        memcpy(mock_pkt, mock_in + mock_pos, l);
        mock_pos += l;
        mock_plen = (int)l;
        mock_pep = 0;
        break;
    }
    case usbd_evt_eprx: {
        ep &= 0x07;
        if (mock_pos >= mock_n) return;
        size_t l = mock_in[mock_pos++] % 65;
        if (l > mock_n - mock_pos) l = mock_n - mock_pos;
        memcpy(mock_pkt, mock_in + mock_pos, l);
        mock_pos += l;
        mock_plen = (int)l;
        mock_pep = ep;
        break;
    }
    case usbd_evt_eptx:
        ep = (ep & 0x07) | 0x80;
        break;
    default:
        ep &= 0x87;
        break;
    }
    cb(dev, evt, ep);
}

static uint16_t mock_frame_no(void) { return 0; }

/* Like the real drivers: an 18-byte string descriptor with the chip serial number in UTF-16. */
static uint16_t mock_get_serialno_desc(void *buffer) {
    static const char hex[] = "0123456789ABCDEF";
    uint8_t *b = buffer;
    b[0] = 18;
    b[1] = USB_DTYPE_STRING;
    for (int i = 0; i < 8; i++) {
        b[2 + 2 * i] = (uint8_t)hex[(0x1234ABCDu >> (28 - 4 * i)) & 0xF];
        b[3 + 2 * i] = 0;
    }
    return 18;
}

#define MOCK_DRIVER_INIT { mock_getinfo, mock_enable, mock_connect, mock_setaddr, mock_ep_config, \
    mock_ep_deconfig, mock_ep_read, mock_ep_write, mock_ep_setstall, mock_ep_isstalled, mock_poll, \
    mock_frame_no, mock_get_serialno_desc }

#endif
