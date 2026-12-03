// SPDX-License-Identifier: AGPL-3.0-or-later
#include "usb_headset.h"
void usb_headset_init(void) {}
void usb_headset_shutdown(void) {}
size_t usb_headset_devices(usb_headset_device *out, size_t capacity)
{
    // Host has no UAC transport. The snapshot API still exists when USB is Off.
    (void)out;
    (void)capacity;
    return 0;
}
void usb_headset_rescan(void) {}
int usb_headset_scanning(void) { return 0; }
