/* Fuzz the upstream demo device (demo/cdc_loop.c: CDC-ACM loopback + HID mouse combo) on top of the
 * USB core, through usbd_poll(), with the mock hardware driver from mock_driver.h replaying host
 * traffic from the input (record format there).
 *
 * The demo's main() is `init; while (1) usbd_poll();`. Its setup function and callbacks are static,
 * so this harness compiles cdc_loop.c into its own translation unit (renaming its main) and runs the
 * same three init calls, then polls until the input is consumed.
 *
 * State: the demo's globals (udev, ubuf, fifo, fpos, cdc_line, hid_report_data) are reset per input.
 * hid_mouse_move()'s function-local step counter `t` cannot be reset from outside; it only picks which
 * constant mouse delta the next HID IN report carries, so it does not change any control flow in the
 * code under test.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "mock_driver.h"

#define main cdc_loop_demo_main
#include "../../demo/cdc_loop.c"
#undef main

const struct usbd_driver usbd_otgfs = MOCK_DRIVER_INIT;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static struct usb_cdc_line_coding cdc_line_init;
    static int saved;
    if (!saved) {
        cdc_line_init = cdc_line;
        saved = 1;
    }
    memset(&udev, 0, sizeof udev);
    memset(ubuf, 0, sizeof ubuf);
    memset(fifo, 0, sizeof fifo);
    fpos = 0;
    cdc_line = cdc_line_init;
    memset(&hid_report_data, 0, sizeof hid_report_data);
    mock_reset(data, size, USBD_HW_ENABLED | USBD_HW_SPEED_FS);

    /* demo/cdc_loop.c main(), minus the endless loop */
    cdc_init_usbd();
    usbd_enable(&udev, true);
    usbd_connect(&udev, true);
    while (mock_pending()) usbd_poll(&udev);
    return 0;
}
