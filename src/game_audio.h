// SPDX-License-Identifier: AGPL-3.0-or-later
// The console's game sound (Avcap2 audio capture, 48 kHz stereo float), opened ONCE in the core
// and shared: Bluetooth, USB headsets, and Go Live each acquire it and release it.
// Four independent consumer slots support all three simultaneously. The capture stays open
// while any consumer holds it and is terminated only when the last one lets go. A reader thread of its own fills a bounded queue
// per consumer (the oldest records go when a consumer is slow; the capture is never blocked
// by one), straight from the capture, before the headset's call mix is added. If the reads
// fail or stop, the capture is opened again (0.5 s, then 1, 2, 5 s apart) while anyone holds it.
// The Bluetooth link is never touched by any of this.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// A consumer id (0 or more), or -1 when all slots are taken. Starts the capture if this is the
// first holder; it opens in the background (ga_live tells when).
int ga_acquire(void);
// As ga_acquire, for a Bluetooth or USB-audio headset that plays the sound: while one holds it and
// the capture is open, the console's own output (the TV) is muted if the "mute_tv" pref is on.
int ga_acquire_headset(void);
// Probe crash marker at startup. Defer recovery until app ready or 15 seconds.
void ga_tv_start(const char *directory);
void ga_tv_app_ready(void);
// Unmute if possibly muted; final prevents any further mute.
void ga_tv_unmute(int final);
// Async-signal-safe (an atomic and one system call, no lock, no log): unmutes the TV at once if
// this process may have muted it, or a crashed run did (the marker seen at start). For crash and
// SIGTERM handlers (core_exit.c); the marker file stays for the next start. 0 or the call's
// result when it unmuted, 1 when there was nothing to do. A second call does nothing.
int ga_tv_unmute_now(void);
// Lets go; when the last holder leaves, waits (up to 3 s) until the capture is terminated.
void ga_release(int id);
// Copies up to max_bytes of interleaved stereo float (a whole number of 8-byte frames; one record
// at a time). Returns the bytes, 0 when nothing is waiting, -1 while the capture is down.
int ga_read(int id, float *pcm, unsigned max_bytes);
// As ga_read, for a consumer that turns the sound into timed output (Go Live): records older than
// stale_ms (0: keep all) are discarded when read, and *discontinuity (may be NULL) is set to 1 when
// the sound returned now does not follow the sound returned before it (records dropped or discarded,
// or the capture was opened again): start a clean frame, never join the two inside one.
int ga_read2(int id, float *pcm, unsigned max_bytes, unsigned stale_ms, int *discontinuity);
// Snapshot of unread frames and pending discontinuity (not consumed by this call).
unsigned ga_queued_frames(int id, int *discontinuity);
// 1 while the capture is open.
int ga_live(void);

#ifdef __cplusplus
}
#endif
