// SPDX-License-Identifier: AGPL-3.0-or-later
// Keyframe requests (PLI) from the viewer, paced across every camera (deliverables 1360).
// Header-only C, no clock: the video thread (voice_audio.c video_main) asks which stream may send its
// PLI now; tests/video_crowd.c drives it through a call of 12 cameras.
//
// Before: each stream sent its PLI as soon as it wanted one, limited only per stream (VRTP_PLI_MIN_MS),
// so a page scroll, a call joined with many cameras on, or a backlog that made every stream skip to
// a keyframe sent them all in the same tick, and every sender's keyframe (100-370 packets each)
// arrived together: the receive queue overflowed and the loss asked for more keyframes.
//
// Now: one request at a time across the call. Urgent ones (a stream that has had no keyframe yet: a
// tile just scrolled into view, a camera that just joined, the watched stream) go first and at most
// one per VKR_URGENT_SPACING_MS, so a page of 4 new tiles has all its requests out within 75 ms. The
// others (a stream that lost packets and wants to resynchronise) go one per VKR_SPACING_MS, the
// longest waiting first. The per-stream VRTP_PLI_MIN_MS still holds for every request.
#pragma once
#include <stdint.h>

#ifndef VRTP_PLI_MIN_MS
#define VRTP_PLI_MIN_MS 1000
#endif
#define VKR_URGENT_SPACING_MS 25 // first keyframes: one request per this, across the call
#define VKR_SPACING_MS 150       // resynchronising streams: one request per this, after any request

typedef struct {
    int want;          // the stream wants a keyframe (vrtp_rx.want_pli)
    int urgent;        // no keyframe yet since it opened (or the watched stream)
    int64_t since_ms;  // when it started wanting
    int64_t last_ms;   // its last request, -1 never (the per-stream limit)
} vkr_cand;

typedef struct {
    int64_t last_ms, last_urgent_ms; // -1 never
    unsigned sent, urgent_sent, deferred;
} vkr_pacer;

static inline void vkr_init(vkr_pacer *p)
{
    p->last_ms = p->last_urgent_ms = -1;
    p->sent = p->urgent_sent = p->deferred = 0;
}

// The stream to send a request for now, or -1. Records it in the pacer; the caller sends it (and
// clears want). Call again in the same tick: spacing makes it -1 until the next slot.
static inline int vkr_pick(vkr_pacer *p, const vkr_cand *c, int n, int64_t now)
{
    int urgent = -1, normal = -1, waiting = 0;
    for (int i = 0; i < n; i++) {
        if (!c[i].want || (c[i].last_ms >= 0 && now - c[i].last_ms < VRTP_PLI_MIN_MS))
            continue;
        waiting++;
        if (c[i].urgent) {
            if (urgent < 0 || c[i].since_ms < c[urgent].since_ms)
                urgent = i;
        } else if (normal < 0 || c[i].since_ms < c[normal].since_ms)
            normal = i;
    }
    const int urgent_free = p->last_urgent_ms < 0 || now - p->last_urgent_ms >= VKR_URGENT_SPACING_MS;
    const int normal_free = urgent_free && (p->last_ms < 0 || now - p->last_ms >= VKR_SPACING_MS);
    int pick = -1;
    if (urgent >= 0 && urgent_free)
        pick = urgent, p->urgent_sent++;
    else if (normal >= 0 && normal_free)
        pick = normal;
    if (pick < 0) {
        p->deferred += waiting > 0;
        return -1;
    }
    p->sent++;
    p->last_ms = now;
    p->last_urgent_ms = now; // any request spaces the next urgent one too
    return pick;
}
