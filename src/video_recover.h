// SPDX-License-Identifier: AGPL-3.0-or-later
// One camera's trouble stays its own (deliverables 1360). Header-only C, no clock, no locks: the video
// thread (voice_audio.c video_decode_unit) keeps one vrec_stream per received camera and one
// vrec_load for the whole call; tests/video_crowd.c drives it with a loss burst and a stalled decoder.
//
// 1. Overload. Before: when the receive queue held more than VDEC_BACKLOG datagrams, EVERY stream
//    that met a P unit skipped to its next keyframe and asked for one. One camera whose decode was
//    slow (or whose keyframes came in a burst) froze every tile and asked every sender for a keyframe
//    at once, which made the next backlog. Now: only the streams taking at least their fair share of
//    the recent decode time (own * active >= total) skip; the others keep decoding. When the load is
//    even (the console is simply short of time) every stream still skips, as before. A stream whose
//    decode alone holds over half of the thread (VREC_HOG_PERCENT) skips even without a backlog.
// 2. A stalled decoder. Before: a decoder that kept taking units and gave no picture (lost reference,
//    a bad unit the resync did not clear) left that tile frozen until the call was left and joined
//    again. Now: VREC_STALL_MS of units without a picture resynchronises it and asks for a keyframe;
//    the VREC_REOPEN_AFTER-th time within VREC_WINDOW_MS it closes the decoder, which reopens on the
//    next keyframe. Nothing else in the call is touched.
#pragma once
#include <stdint.h>

#define VREC_HALF_LIFE_MS 500 // decode time counts half after this long
#define VREC_STALL_MS 1500    // units arriving, no picture, this long: resynchronise
#define VREC_STALL_UNITS 10   // ... and at least this many units in that time
#define VREC_REOPEN_AFTER 2   // the Nth stall within VREC_WINDOW_MS closes the decoder instead
#define VREC_WINDOW_MS 10000
// A stream whose decode alone holds more than half of the video thread (decayed load at steady state is
// share x half-life / ln 2) skips to its next keyframe even before the queue backs up, as long as
// another stream is decoding: its own picture drops to about one a keyframe, the others keep theirs.
#define VREC_HOG_PERCENT 50
#define VREC_HOG_US (VREC_HALF_LIFE_MS * 1000.0 * 1.4427 * VREC_HOG_PERCENT / 100.0)

// Decayed decode time (microseconds, half-life VREC_HALF_LIFE_MS).
typedef struct {
    double us;
    int64_t at;
} vrec_load;

static inline double vrec_load_now(const vrec_load *l, int64_t now)
{
    if (l->us <= 0.0 || now <= l->at)
        return l->us;
    int64_t dt = now - l->at;
    double v = l->us;
    while (dt >= VREC_HALF_LIFE_MS && v > 0.0) // whole halvings, then linear within the half-life
        v *= 0.5, dt -= VREC_HALF_LIFE_MS;
    return v * (1.0 - 0.5 * (double)dt / VREC_HALF_LIFE_MS);
}
static inline void vrec_load_add(vrec_load *l, int64_t now, double us)
{
    l->us = vrec_load_now(l, now) + us;
    l->at = now;
}

// 1. Skip this stream to its next keyframe? backlog: datagrams queued; active: streams decoding.
static inline int vrec_should_skip(unsigned backlog, unsigned threshold, double own_us, double total_us, int active)
{
    if (active > 1 && own_us >= VREC_HOG_US)
        return 1; // a hog: the others must not wait on it
    if (backlog <= threshold)
        return 0;
    if (active <= 1 || total_us <= 0.0)
        return 1;
    return own_us * active >= total_us;
}

// 2. The stall watch.
enum { VREC_OK = 0, VREC_RESYNC, VREC_REOPEN };
typedef struct {
    int64_t since_ms;   // last picture, or when the watch (re)started; -1 not started
    unsigned units;     // units since then
    int64_t stalls[VREC_REOPEN_AFTER];
    unsigned resyncs, reopens;
} vrec_stream;

static inline void vrec_init(vrec_stream *w)
{
    w->since_ms = -1;
    w->units = 0;
    for (int i = 0; i < VREC_REOPEN_AFTER; i++)
        w->stalls[i] = -1;
    w->resyncs = w->reopens = 0;
}
static inline void vrec_picture(vrec_stream *w, int64_t now)
{
    w->since_ms = now;
    w->units = 0;
}
// A unit went to the decoder and no picture came out. Returns what to do now.
static inline int vrec_unit(vrec_stream *w, int64_t now)
{
    if (w->since_ms < 0)
        w->since_ms = now;
    w->units++;
    if (w->units < VREC_STALL_UNITS || now - w->since_ms < VREC_STALL_MS)
        return VREC_OK;
    w->since_ms = now; // the next check is VREC_STALL_MS from here
    w->units = 0;
    int recent = 1;
    for (int i = 0; i < VREC_REOPEN_AFTER; i++)
        recent += w->stalls[i] >= 0 && now - w->stalls[i] < VREC_WINDOW_MS;
    for (int i = VREC_REOPEN_AFTER - 1; i > 0; i--)
        w->stalls[i] = w->stalls[i - 1];
    w->stalls[0] = now;
    if (recent >= VREC_REOPEN_AFTER) {
        w->reopens++;
        for (int i = 0; i < VREC_REOPEN_AFTER; i++)
            w->stalls[i] = -1;
        return VREC_REOPEN;
    }
    w->resyncs++;
    return VREC_RESYNC;
}
