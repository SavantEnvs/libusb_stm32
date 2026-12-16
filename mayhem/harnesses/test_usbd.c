/* Known-answer functional test for libusb_stm32's USB core (src/usbd_core.c) driving the upstream
 * demo device (demo/cdc_loop.c), on the same mock driver the fuzzers use. Each case replays a scripted
 * host transaction through usbd_poll() and checks what the stack sent back (IN data, stalls, address,
 * endpoint configuration) against values fixed by the USB 2.0 spec and the demo's descriptors.
 * Prints one TAP-style line per case and a final "SUMMARY passed=P failed=F" line.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "mock_driver.h"

#define main cdc_loop_demo_main
#include "../../demo/cdc_loop.c"
#undef main

const struct usbd_driver usbd_otgfs = MOCK_DRIVER_INIT;

static uint8_t in_data[1024]; static size_t in_len;      /* bytes written to IN endpoint 0x80 */
static uint8_t out81[1024]; static size_t out81_len;     /* bytes written to 0x81 (CDC data IN) */
static int zlp80, stalls, last_addr = -1, configs;
static void on_write(uint8_t ep, const void *buf, uint16_t blen) {
    if (ep == 0x80) { if (blen == 0) zlp80++; memcpy(in_data + in_len, buf, blen); in_len += blen; }
    if (ep == 0x81 && blen) { memcpy(out81 + out81_len, buf, blen); out81_len += blen; }
}
static void on_stall(uint8_t ep, bool s) { if (s) stalls++; (void)ep; }
static void on_setaddr(uint8_t a) { last_addr = a; }
static void on_config(uint8_t ep, uint8_t t, uint16_t s) { (void)t; (void)s; if (ep) configs++; }

static void run(const uint8_t *d, size_t n) {
    in_len = out81_len = 0; zlp80 = stalls = configs = 0; last_addr = -1;
    mock_reset(d, n, USBD_HW_ENABLED | USBD_HW_SPEED_FS);
    while (mock_pending()) usbd_poll(&udev);
}
static void fresh(void) {
    memset(&udev, 0, sizeof udev); fpos = 0;
    mock_on_write = on_write; mock_on_stall = on_stall; mock_on_setaddr = on_setaddr; mock_on_config = on_config;
    cdc_init_usbd(); usbd_enable(&udev, true); usbd_connect(&udev, true);
    static const uint8_t reset[] = {0, 0};
    run(reset, sizeof reset);
}

static int passed, failed;
static void check(int ok, const char *name) {
    printf("%sok %d - %s\n", ok ? "" : "not ", passed + failed + 1, name);
    if (ok) passed++; else failed++;
}

#define SETUP(t, r, v, i, l) 6, 0, t, r, (v) & 0xFF, (v) >> 8, (i) & 0xFF, (i) >> 8, (l) & 0xFF, (l) >> 8
#define TX 4, 0
#define RX0(n) 5, 0, n

int main(void) {
    /* 1. GET_DESCRIPTOR(device), 8-byte EP0: 18 bytes in 3 packets, then the status OUT. */
    fresh();
    { const uint8_t s[] = {SETUP(0x80, 6, 0x0100, 0, 64), TX, TX, TX, TX, RX0(0)};
      static const uint8_t want[18] = {0x12, 0x01, 0x00, 0x02, 0xEF, 0x02, 0x01, 0x08, 0x83, 0x04,
                                       0x40, 0x57, 0x00, 0x01, 0x01, 0x02, 0xFE, 0x01};
      run(s, sizeof s);
      check(in_len == 18 && !memcmp(in_data, want, 18) && stalls == 0, "GET_DESCRIPTOR device returns the 18-byte descriptor"); }

    /* 2. wLength shorter than the descriptor truncates the IN stage. */
    { const uint8_t s[] = {SETUP(0x80, 6, 0x0100, 0, 8), TX, TX};
      run(s, sizeof s);
      check(in_len == 8 && in_data[0] == 0x12 && in_data[7] == 0x08, "GET_DESCRIPTOR truncated to wLength"); }

    /* 3. Configuration descriptor: wTotalLength bytes. */
    { const uint8_t s[] = {SETUP(0x80, 6, 0x0200, 0, 0xFF), TX, TX, TX, TX, TX, TX, TX, TX, TX, TX, TX, TX, TX, TX};
      run(s, sizeof s);
      check(in_len >= 4 && in_data[1] == 2 && in_len == (size_t)(in_data[2] | in_data[3] << 8) && in_len == sizeof config_desc,
            "GET_DESCRIPTOR configuration returns wTotalLength bytes"); }

    /* 4. Internal serial-number string comes from the driver. */
    { const uint8_t s[] = {SETUP(0x80, 6, 0x03FE, 0, 0xFF), TX, TX, TX};
      run(s, sizeof s);
      check(in_len == 18 && in_data[0] == 18 && in_data[1] == 3 && in_data[2] == '1' && in_data[16] == 'D',
            "GET_DESCRIPTOR serial number from driver"); }

    /* 5. SET_ADDRESS without USBD_HW_ADDRFST is applied after the status IN completes. */
    { const uint8_t s[] = {SETUP(0x00, 5, 0x0005, 0, 0)};
      run(s, sizeof s);
      int before = last_addr, zlp = zlp80;
      const uint8_t t[] = {TX};
      run(t, sizeof t);
      check(before == -1 && zlp == 1 && last_addr == 5 && udev.status.device_state == usbd_state_addressed,
            "SET_ADDRESS deferred to status stage"); }

    /* 6. SET_CONFIGURATION 1 configures the 4 data endpoints; GET_CONFIGURATION reads it back. */
    { const uint8_t s[] = {SETUP(0x00, 9, 1, 0, 0), TX};
      run(s, sizeof s);
      int cfg = configs;
      const uint8_t g[] = {SETUP(0x80, 8, 0, 0, 1), TX};
      run(g, sizeof g);
      check(cfg == 4 && in_len == 1 && in_data[0] == 1 && udev.status.device_state == usbd_state_configured,
            "SET_CONFIGURATION / GET_CONFIGURATION"); }

    /* 7. CDC loopback echoes bulk OUT data on the bulk IN endpoint. */
    { const uint8_t s[] = {5, 1, 5, 'h', 'e', 'l', 'l', 'o'};
      run(s, sizeof s);
      check(out81_len == 5 && !memcmp(out81, "hello", 5), "CDC loopback echoes OUT data"); }

    /* 8. SET_LINE_CODING (DATA OUT stage) then GET_LINE_CODING returns the same 7 bytes. */
    { const uint8_t s[] = {SETUP(0x21, 0x20, 0, 0, 7), RX0(7), 0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08, TX,
                           SETUP(0xA1, 0x21, 0, 0, 7), TX, TX};
      static const uint8_t want[7] = {0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08};
      run(s, sizeof s);
      check(in_len == 7 && !memcmp(in_data, want, 7) && cdc_line.dwDTERate == 115200, "SET/GET_LINE_CODING round trip"); }

    /* 9. Unknown request is answered with a STALL on both EP0 directions. */
    { const uint8_t s[] = {SETUP(0xC0, 0x55, 0, 0, 4)};
      run(s, sizeof s);
      check(stalls == 2 && in_len == 0, "unsupported request stalls EP0"); }

    /* 10. DATA OUT stage longer than the control buffer is refused. */
    { const uint8_t s[] = {SETUP(0x21, 0x20, 0, 0, 0x200)};
      run(s, sizeof s);
      check(stalls == 2, "oversized DATA OUT stage stalls"); }

    /* 11. HID report descriptor via the interface GET_DESCRIPTOR. */
    { const uint8_t s[] = {SETUP(0x81, 6, 0x2200, 2, 0xFF), TX, TX, TX, TX, TX, TX, TX, TX, TX, TX, TX, TX};
      run(s, sizeof s);
      check(in_len == sizeof hid_report_desc && in_data[0] == 0x05 && in_data[1] == 0x01, "HID report descriptor"); }

    printf("SUMMARY passed=%d failed=%d\n", passed, failed);
    return failed ? 1 : 0;
}
