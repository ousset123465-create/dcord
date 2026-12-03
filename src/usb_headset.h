// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Always/Manual lease kernel-held audio during calls. One worker, at most two streams.
void usb_headset_init(void);
// Requests stop and waits at most 14 s (includes handback verification).
// Does not perform device ioctls on the caller.
void usb_headset_shutdown(void);

typedef struct {
    uint16_t vid, pid, uac_version;
    // reason also carries runtime state: taken during calls, In use, Replug to use again.
    char node[64], name[128], reason[160];
    int can_play, can_record, kernel_driver_attached, eligible, active;
    int active_out, active_in;
} usb_headset_device;
// Copies a consistent snapshot (up to capacity entries); returns total connected
// audio devices. NULL/0 queries the count.
size_t usb_headset_devices(usb_headset_device *out, size_t capacity);

// Asks the worker for one scan of the USB nodes now (src/usb_scan.h); returns at once. No audio port is
// opened or closed, and nodes already read are not reopened.
void usb_headset_rescan(void);
// 1 while the list may be incomplete: no scan finished yet, or a new device is settling.
int usb_headset_scanning(void);

#ifdef __cplusplus
}
#endif
