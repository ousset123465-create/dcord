// SPDX-License-Identifier: AGPL-3.0-or-later
// When usb_headset.cpp's one worker looks at /dev/ugen*: every second, and at once when a screen asks
// (it was entered, or Refresh). Asking any number of times before the worker gets to it is one scan,
// and only the worker scans, so two never run together. Pure, host-tested (tests/usb_scan.c).
#pragma once
#include <stdint.h>

#define USB_SCAN_PERIOD_MS 1000u
#define USB_SCAN_SETTLE_MS 2000u // a new node is left alone this long: the PS5 attaches its drivers first

typedef struct {
    uint64_t next;        // worker only
    int asked;            // atomic
    int known;            // atomic: the last scan left no device unread
} usb_scan;

// Any thread.
static inline void usb_scan_ask(usb_scan *s) { __atomic_store_n(&s->asked, 1, __ATOMIC_RELEASE); }

// Any thread: no result yet (the core just started), a new device still settles, or a scan was asked for.
static inline int usb_scan_busy(const usb_scan *s)
{
    return !__atomic_load_n(&s->known, __ATOMIC_ACQUIRE) || __atomic_load_n(&s->asked, __ATOMIC_ACQUIRE);
}

// Worker: scan now? A scan that was asked for restarts the period.
static inline int usb_scan_due(usb_scan *s, uint64_t now)
{
    if (!__atomic_exchange_n(&s->asked, 0, __ATOMIC_ACQ_REL) && now < s->next)
        return 0;
    s->next = now + USB_SCAN_PERIOD_MS;
    return 1;
}

// Worker, after a scan: unread = nodes it will look at again (settling or busy).
static inline void usb_scan_result(usb_scan *s, unsigned unread) { __atomic_store_n(&s->known, unread == 0, __ATOMIC_RELEASE); }
