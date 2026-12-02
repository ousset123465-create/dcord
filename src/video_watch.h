// SPDX-License-Identifier: AGPL-3.0-or-later
// The size of the one stream open in the viewer, up to 1920x1080: the quality choice (Auto / 720p /
// 1080p) and its automatic downgrade. Pure, header-only C (no clock, no I/O, no lock): src/web.c
// drives it per GET /api/video_frame, the app shares the choices, tests/video_watch.cpp checks it.
//
// Only a request with view=full and a bound over VFRAME_TILE_MAX_* is the viewer. Tiles and
// thumbnails never ask for more than that and keep the ladder's sizes (video_policy.h).
//
//   step 0 640x360   1 1280x720   2 1920x1080      (always a bound: never larger than the source)
//   Auto   starts at 1, up to 2     720p starts at 1, cap 1     1080p starts at 2, cap 2
//   down one step at once when, over a window of VWATCH_WINDOW_MS:
//     - the app dropped a frame as stale (its own counter), or
//     - the core's ladder lost a tier (overload drops, decode errors, decode too slow), or
//     - the app came back late for the next frame on average (VWATCH_LATE_MS after an answer)
//   up one step after need_ms of good windows with frames shown: 3 s at first, then 5 s after a
//   downgrade, doubled by every further one up to VWATCH_NEED_MAX_MS, so it does not oscillate.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { VWATCH_AUTO = 0, VWATCH_720 = 720, VWATCH_1080 = 1080 }; // the request's q=
#define VWATCH_STEPS 3
#define VWATCH_WINDOW_MS 1000
#define VWATCH_UP_MS 3000
#define VWATCH_UP_AFTER_DOWN_MS 5000
#define VWATCH_NEED_MAX_MS 40000
#define VWATCH_GAP_MS 1500 // no request this long: the viewer was closed, start again
#define VWATCH_LATE_MS 134 // the app waits 67 ms after a frame; twice that means it cannot keep up

typedef struct {
    unsigned w, h;
} vwatch_size;
// 1088: the coded height of a 1080p stream whose crop is not applied.
static const vwatch_size vwatch_steps[VWATCH_STEPS] = {{640, 360}, {1280, 720}, {1920, 1088}};

static inline int vwatch_choice(int q) { return q == VWATCH_720 || q == VWATCH_1080 ? q : VWATCH_AUTO; }
static inline int vwatch_cap(int choice) { return vwatch_choice(choice) == VWATCH_720 ? 1 : 2; }
static inline int vwatch_start(int choice) { return vwatch_choice(choice) == VWATCH_1080 ? 2 : 1; }

typedef struct {
    char user[24]; // "" nobody
    int choice, step, have_tier, tier;
    int64_t seen_ms, window_ms, good_since, need_ms, sent_ms; // sent_ms -1: no answer to time
    unsigned consumed, stale;    // the app's counters at the window's start
    unsigned turns;              // answers timed in the window, and their summed turnaround
    int64_t turn_ms;
    unsigned downs, ups;
    int lost_tier;               // the ladder went down in this window
    const char *reason;          // of the last move
} vwatch;

static inline void vwatch_reset_(vwatch *w, const char *user, int choice, unsigned consumed, unsigned stale, int64_t now)
{
    memset(w, 0, sizeof *w);
    snprintf(w->user, sizeof w->user, "%s", user);
    w->choice = vwatch_choice(choice);
    w->step = vwatch_start(choice);
    w->seen_ms = w->window_ms = w->good_since = now;
    w->need_ms = VWATCH_UP_MS;
    w->sent_ms = -1;
    w->consumed = consumed, w->stale = stale;
    w->reason = "start";
}

// One viewer request. consumed / stale: the app's cumulative counters for user. tier: the ladder's
// tier now, -1 when it has none. Returns -1 / +1 when the step moved, 0 otherwise.
static inline int vwatch_ask(vwatch *w, const char *user, int choice, unsigned consumed, unsigned stale, int tier,
                             int64_t now)
{
    if (strcmp(w->user, user) || w->choice != vwatch_choice(choice) || now - w->seen_ms > VWATCH_GAP_MS ||
        consumed < w->consumed || stale < w->stale) // another stream or choice, reopened, or the app restarted
        vwatch_reset_(w, user, choice, consumed, stale, now);
    w->seen_ms = now;
    if (w->sent_ms >= 0) {
        w->turns++;
        w->turn_ms += now - w->sent_ms;
        w->sent_ms = -1;
    }
    if (w->have_tier && tier >= 0 && tier < w->tier)
        w->lost_tier = 1;
    w->have_tier = tier >= 0;
    w->tier = tier;
    if (now - w->window_ms < VWATCH_WINDOW_MS)
        return 0;
    const unsigned shown = consumed - w->consumed, dropped = stale - w->stale;
    const int late = w->turns >= 3 && w->turn_ms / w->turns > VWATCH_LATE_MS;
    const int lost = w->lost_tier;
    const int64_t began = w->window_ms;
    w->window_ms = now;
    w->consumed = consumed, w->stale = stale;
    w->turns = 0, w->turn_ms = 0, w->lost_tier = 0;
    if (dropped || lost || late) {
        w->good_since = -1;
        if (w->step == 0)
            return 0;
        w->step--;
        w->need_ms = w->downs++ ? w->need_ms * 2 : VWATCH_UP_AFTER_DOWN_MS;
        if (w->need_ms > VWATCH_NEED_MAX_MS)
            w->need_ms = VWATCH_NEED_MAX_MS;
        w->reason = dropped ? "app dropped frames" : lost ? "core overloaded" : "app behind";
        return -1;
    }
    if (!shown) { // nothing on screen: proves nothing
        w->good_since = -1;
        return 0;
    }
    if (w->good_since < 0)
        w->good_since = began;
    if (now - w->good_since >= w->need_ms && w->step < vwatch_cap(w->choice)) {
        w->step++;
        w->ups++;
        w->good_since = now;
        w->reason = "stable";
        return 1;
    }
    return 0;
}
// A frame went out to the viewer (call it after the reply was written).
static inline void vwatch_sent(vwatch *w, const char *user, int64_t now)
{
    if (!strcmp(w->user, user))
        w->sent_ms = now;
}

// Bytes a second for NV12 (YUV 4:2:0, 1.5 bytes a pixel, the same as I420) at w x h and fps.
static inline double vwatch_mb_per_s(unsigned w, unsigned h, unsigned fps) { return w * (double)h * 1.5 * fps / 1e6; }
