// SPDX-License-Identifier: AGPL-3.0-or-later
// The USB scan's timing (src/usb_scan.h), as usb_headset.cpp's worker runs it: first look at once, one
// scan per ask however often it is asked, the one-second period kept, never two scans together.
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include "../src/usb_scan.h"

static usb_scan s;
static int running, scans, overlap, stop;

static void *worker(void *arg)
{
    uint64_t now = 0; // stands still: only asked-for scans are due after the first
    (void)arg;
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        if (usb_scan_due(&s, now)) {
            if (__atomic_fetch_add(&running, 1, __ATOMIC_ACQ_REL)) overlap = 1;
            usleep(2000);
            __atomic_fetch_add(&scans, 1, __ATOMIC_ACQ_REL);
            usb_scan_result(&s, 0);
            __atomic_fetch_sub(&running, 1, __ATOMIC_ACQ_REL);
        }
        usleep(100);
    }
    return NULL;
}

static void *asker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 1000; i++) usb_scan_ask(&s);
    return NULL;
}

// Core start with one device plugged in: ms until it is read. The worker loops every 10 ms.
static unsigned first_result(uint64_t first_look)
{
    usb_scan t = {.next = first_look};
    uint64_t seen = 0;
    int have_seen = 0;
    for (uint64_t now = 0;; now += 10) {
        if (!usb_scan_due(&t, now)) continue;
        if (!have_seen) { seen = now; have_seen = 1; }
        if (now - seen >= USB_SCAN_SETTLE_MS) return (unsigned)now;
        usb_scan_result(&t, 1);
        assert(usb_scan_busy(&t)); // the screens say "Scanning for audio devices..." meanwhile
    }
}

int main(void)
{
    usb_scan t = {0};
    assert(usb_scan_busy(&t)); // nothing known yet: "Scanning", not an empty list
    assert(usb_scan_due(&t, 12345)); // the first look is at once
    usb_scan_result(&t, 1);
    assert(usb_scan_busy(&t)); // a node is settling
    assert(!usb_scan_due(&t, 12345 + 999) && usb_scan_due(&t, 12345 + 1000)); // the period is still one second
    usb_scan_result(&t, 0);
    assert(!usb_scan_busy(&t));
    // An ask between two periods: exactly one scan, at once, and the period restarts from it.
    for (int i = 0; i < 5; i++) usb_scan_ask(&t);
    assert(usb_scan_busy(&t));
    assert(usb_scan_due(&t, 13600));
    for (int i = 0; i < 100; i++) assert(!usb_scan_due(&t, 13600 + (uint64_t)i * 9));
    assert(usb_scan_due(&t, 14600));
    // Many screens asking at once, one worker: never two scans together, never one per ask.
    pthread_t w, a[8];
    pthread_create(&w, NULL, worker, NULL);
    for (int i = 0; i < 8; i++) pthread_create(&a[i], NULL, asker, NULL);
    for (int i = 0; i < 8; i++) pthread_join(a[i], NULL);
    while (usb_scan_busy(&s)) usleep(100);
    usleep(5000);
    const int many = scans;
    usb_scan_ask(&s);
    while (usb_scan_busy(&s)) usleep(100);
    usleep(5000);
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    pthread_join(w, NULL);
    assert(!overlap && many < 100 && scans == many + 1);
    const unsigned before = first_result(5000), after = first_result(0);
    assert(before == 7000 && after == 2000);
    printf("USB scan: first result %u ms after the core starts (was %u), one scan per ask, 8000 concurrent asks -> %d scans, none overlapping\n",
           after, before, many);
    return 0;
}
