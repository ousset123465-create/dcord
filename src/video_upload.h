// SPDX-License-Identifier: AGPL-3.0-or-later
// Video texture uploads on the UI thread, bounded per UI frame (deliverables 1360, many cameras).
// Header-only C, no allocation, no GL, no clock: the app's UI loop (app/src/main.cpp) asks which
// pending tile pictures to upload this frame, times each glTexSubImage2D, and feeds the time back;
// tests/video_crowd.c drives it with 12 cameras.
//
// Before: every tile picture that arrived since the last UI frame was uploaded in that frame. On the
// console one RGBA glTexSubImage2D measured 12.5 ms, so a frame in which 4 tiles and the watched
// stream all had a new picture spent 5 x 12.5 ms in the draw.
//
// Now: each tile keeps only its newest picture (an older one waiting is replaced, never uploaded),
// and a UI frame uploads tile pictures only while their estimated cost fits VUP_BUDGET_US. The
// estimate is learned from the measured uploads (ns per byte, an exponential average), seeded with
// the console's number. Order: a tile that has waited VUP_MAX_WAIT_FRAMES goes first (no tile
// starves), then the longest waiting (the focused tile breaks a tie). A frame always uploads at least one
// picture when something waits, so a picture larger than the whole budget still goes (alone).
//
// The budget held, per UI frame (16.7 ms at 60 fps):
//     tile uploads  <= VUP_BUDGET_US (4 ms), or one picture when a single one costs more;
//     the watched stream's picture (one at most) is uploaded besides, and its measured cost is
//     taken out of the tiles' budget for that frame (main.cpp passes budget - watched cost).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VUP_BUDGET_US 4000u         // tile upload time per UI frame
#define VUP_MAX_WAIT_FRAMES 8u      // a waiting tile goes first after this many UI frames (133 ms at 60 fps)
#define VUP_MAX 32                  // tiles considered per frame (VLIVE_BUDGET is far below)
// Console, deliverables-34 measurements: glTexSubImage2D of one RGBA picture 12.5 ms. The picture
// size of that sample was not logged; 640x360 (921,600 B, the largest tile, video_frame.h) is the
// pessimistic reading: 13.56 ns a byte. Measured uploads replace it within a few frames.
#define VUP_SEED_NS_PER_BYTE (12500000.0 / (640.0 * 360.0 * 4.0))

typedef struct {
    uint32_t bytes;   // the picture's upload size (RGBA: w*h*4; packed NV12: w*h*3/2)
    int focused;      // the tile the user is on (selected / largest): ahead of the others
    uint32_t waited;  // UI frames this picture (or the one it replaced) has waited
    int pending;      // a picture waits
} vup_item;

typedef struct {
    double ns_per_byte;
    unsigned samples;
} vup_cost;

static inline void vup_cost_init(vup_cost *c)
{
    c->ns_per_byte = VUP_SEED_NS_PER_BYTE;
    c->samples = 0;
}

static inline double vup_estimate_us(const vup_cost *c, uint32_t bytes) { return c->ns_per_byte * bytes / 1000.0; }

// One measured upload: an exponential average (1/4 for the first 8, then 1/8), so one slow frame
// (a GPU drain) moves the estimate but does not own it.
static inline void vup_learn(vup_cost *c, uint32_t bytes, uint64_t us)
{
    if (!bytes)
        return;
    const double v = (double)us * 1000.0 / bytes;
    const double k = c->samples < 8 ? 0.25 : 0.125;
    c->ns_per_byte += (v - c->ns_per_byte) * k;
    c->samples++;
}

// A tile's new picture arrived: it replaces one still waiting (coalesced); the wait keeps counting
// from the first, so a tile that always has a fresh picture still reaches VUP_MAX_WAIT_FRAMES.
static inline void vup_arrive(vup_item *it, uint32_t bytes, int focused)
{
    it->bytes = bytes;
    it->focused = focused;
    if (!it->pending)
        it->waited = 0;
    it->pending = 1;
}

// Priority: overdue first, then the longest wait (round robin: every tile gets the same share);
// the focused tile breaks ties, then the index.
static inline int vup_before_(const vup_item *items, int a, int b)
{
    const int oa = items[a].waited >= VUP_MAX_WAIT_FRAMES, ob = items[b].waited >= VUP_MAX_WAIT_FRAMES;
    if (oa != ob)
        return oa;
    if (items[a].waited != items[b].waited)
        return items[a].waited > items[b].waited;
    if (items[a].focused != items[b].focused)
        return items[a].focused;
    return a < b;
}

// This frame's uploads: the indices into items, in order, in out[] (room for n); returns how many.
// *planned_us: their estimated cost. budget_us: what the tiles may take this frame. Pictures not
// chosen stay pending; call vup_frame_end afterwards so their wait counts.
static inline int vup_plan(const vup_item *items, int n, const vup_cost *c, double budget_us, int *out,
                           double *planned_us)
{
    int order[VUP_MAX], m = 0;
    if (n > VUP_MAX)
        n = VUP_MAX;
    for (int i = 0; i < n; i++) {
        if (!items[i].pending)
            continue;
        int at = m++;
        while (at > 0 && vup_before_(items, i, order[at - 1])) {
            order[at] = order[at - 1];
            at--;
        }
        order[at] = i;
    }
    int k = 0;
    double spent = 0.0;
    for (int j = 0; j < m; j++) {
        const double e = vup_estimate_us(c, items[order[j]].bytes);
        // Progress: the first picture of a frame goes even when it alone is over the budget, unless
        // the watched stream already took part of this frame and the picture is not overdue (then
        // it waits a frame; at 30 fps watched and 60 fps UI every other frame is free).
        const int force = k == 0 && (budget_us >= VUP_BUDGET_US || items[order[j]].waited >= VUP_MAX_WAIT_FRAMES);
        if (spent + e > budget_us && !force)
            continue; // a smaller one further down may still fit
        out[k++] = order[j];
        spent += e;
    }
    if (planned_us)
        *planned_us = spent;
    return k;
}

// After the uploads: those done are no longer pending, the others waited one more frame.
static inline void vup_frame_end(vup_item *items, int n, const int *done, int k)
{
    for (int j = 0; j < k; j++)
        items[done[j]].pending = 0, items[done[j]].waited = 0;
    for (int i = 0; i < n && i < VUP_MAX; i++)
        if (items[i].pending)
            items[i].waited++;
}
