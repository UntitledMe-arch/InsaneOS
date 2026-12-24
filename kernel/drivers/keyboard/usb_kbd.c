/*
 * USB keyboard driver.
 * Stub for USB keyboard support via UHCI/EHCI controller.
 * Full USB stack would be needed for complete functionality.
 */
#include "kernel.h"

static int usb_kbd_ready = 0;

void usb_kbd_init(void) {
    /* USB keyboard requires a full USB stack:
     * 1. UHCI/EHCI controller initialization
     * 2. Root hub port enumeration
     * 3. Device descriptor parsing
     * 4. HID class driver
     * 5. Keyboard protocol handling
     * This is a stub - USB keyboard not yet supported.
     */
    usb_kbd_ready = 0;
}

int usb_kbd_available(void) { return usb_kbd_ready; }
