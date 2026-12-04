// SPDX-License-Identifier: AGPL-3.0-or-later
// The core's queue of forwarded access units (src/video_au.h has the wire format): one producer
// (the video thread, or the synthetic source), one subscriber (the app's GET /api/video_au).
// Header-only C, included by src/voice_audio.c (which owns the one queue) and by the host test.
//
//   - Costs nothing while nobody subscribes: vfwd_q_push refuses every unit of a user that is not
//     the subscriber (no copy, no allocation).
//   - Bounded: at most VFWD_Q_SLOTS records and VFWD_Q_BYTES bytes. When full, the OLDEST records go
//     (a reader that is behind then sees a sequence jump and waits for a keyframe; the newest unit,
//     which a reader in step needs next, is never the one lost).
//   - Each record is stored already framed (header + payload), so a read is copies of whole records.
//   - seq is per queue and never reused; gen starts from the clock so a restarted core is a new
//     stream to the app even if its seq starts over.
#pragma once
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "video_au.h"

#define VFWD_Q_SLOTS 256           // ~8 s of 30 fps
#define VFWD_Q_BYTES (12u << 20)   // 1080p at 4 Mbit/s is 0.5 MB/s: ~24 s; a burst of keyframes fits

typedef struct {
    uint8_t *rec; // VFWD_HEADER + au_len bytes
    size_t len;
    uint64_t seq;
} vfwd_entry;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    vfwd_entry e[VFWD_Q_SLOTS];
    unsigned head, count;
    size_t bytes;
    uint64_t seq;          // the last seq given
    uint32_t gen;          // the stream generation the next record carries
    int restart_pending;   // the next record is flagged VFWD_FLAG_RESTART
    int gap_pending;       // the next record is flagged VFWD_FLAG_GAP
    uint32_t last_source;  // the producer's stream id (SSRC), for restarts
    char user[24];         // the subscriber, "" none
    int64_t sub_ms;        // its last GET
    int want_key;          // the subscriber asked for a keyframe (need_key=1)
    // counters (mu)
    unsigned pushed, refused_size, evicted, reads, empty_reads;
    uint64_t bytes_pushed, bytes_read;
} vfwd_queue;

static inline int64_t vfwd_mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static inline uint64_t vfwd_mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static inline void vfwd_q_init(vfwd_queue *q, uint32_t gen0)
{
    memset(q, 0, sizeof *q);
    pthread_mutex_init(&q->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
#ifdef __linux__
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
#endif
    pthread_cond_init(&q->cv, &ca);
    pthread_condattr_destroy(&ca);
    q->gen = gen0 ? gen0 : 1;
    q->restart_pending = 1;
}

// mu held.
static inline void vfwd_q_drop_oldest(vfwd_queue *q)
{
    vfwd_entry *o = &q->e[q->head];
    q->bytes -= o->len;
    free(o->rec);
    o->rec = NULL;
    o->len = 0;
    q->head = (q->head + 1) % VFWD_Q_SLOTS;
    q->count--;
}
static inline void vfwd_q_clear_locked(vfwd_queue *q)
{
    while (q->count)
        vfwd_q_drop_oldest(q);
}

static inline void vfwd_q_free(vfwd_queue *q)
{
    pthread_mutex_lock(&q->mu);
    vfwd_q_clear_locked(q);
    pthread_mutex_unlock(&q->mu);
}

// mu held: the subscription is fresh for user.
static inline int vfwd_q_wanted_locked(const vfwd_queue *q, const char *user, int64_t now_ms)
{
    return q->user[0] && user && strcmp(q->user, user) == 0 && now_ms - q->sub_ms <= VFWD_SUB_TIMEOUT_MS;
}
// 1 when user's units should be forwarded now (the video thread asks before it frames anything).
static inline int vfwd_q_wanted(vfwd_queue *q, const char *user, int64_t now_ms)
{
    pthread_mutex_lock(&q->mu);
    const int w = vfwd_q_wanted_locked(q, user, now_ms);
    pthread_mutex_unlock(&q->mu);
    return w;
}

// The producer: one unit of user's stream source (its SSRC). key: an IDR unit; width/height from
// its SPS (0: none). 1 queued, 0 not wanted (nobody subscribes to user), -1 refused (too big or no
// memory: the next record carries VFWD_FLAG_GAP).
static inline int vfwd_q_push(vfwd_queue *q, const char *user, uint32_t source, const uint8_t *au, size_t n,
                              uint32_t rtp_ts, int key, unsigned width, unsigned height, int64_t now_ms,
                              uint64_t now_us)
{
    pthread_mutex_lock(&q->mu);
    if (!vfwd_q_wanted_locked(q, user, now_ms)) {
        pthread_mutex_unlock(&q->mu);
        return 0;
    }
    if (source != q->last_source) { // another stream for this user (a new SSRC, the synthetic loop)
        if (q->last_source)
            q->gen++;
        q->last_source = source;
        q->restart_pending = 1;
    }
    const size_t len = VFWD_HEADER + n;
    uint8_t *rec = n && n <= VFWD_MAX_AU ? malloc(len) : NULL;
    if (!rec) {
        q->refused_size++;
        q->gap_pending = 1;
        pthread_mutex_unlock(&q->mu);
        return -1;
    }
    while (q->count && (q->count == VFWD_Q_SLOTS || q->bytes + len > VFWD_Q_BYTES)) {
        vfwd_q_drop_oldest(q);
        q->evicted++;
    }
    vfwd_hdr h = {
        .au_len = (uint32_t)n,
        .seq = ++q->seq,
        .at_us = now_us,
        .rtp_ts = rtp_ts,
        .flags = (key ? VFWD_FLAG_KEY : 0u) | (q->gap_pending ? VFWD_FLAG_GAP : 0u) |
                 (q->restart_pending ? VFWD_FLAG_RESTART : 0u),
        .gen = q->gen,
        .width = width,
        .height = height,
    };
    vfwd_put_header(rec, &h);
    memcpy(rec + VFWD_HEADER, au, n);
    vfwd_entry *e = &q->e[(q->head + q->count) % VFWD_Q_SLOTS];
    e->rec = rec;
    e->len = len;
    e->seq = h.seq;
    q->count++;
    q->bytes += len;
    q->gap_pending = q->restart_pending = 0;
    q->pushed++;
    q->bytes_pushed += n;
    pthread_cond_broadcast(&q->cv);
    pthread_mutex_unlock(&q->mu);
    return 1;
}

// mu held: wait until the clock passes deadline_ms or the cv is signalled.
static inline void vfwd_q_wait_locked(vfwd_queue *q, int64_t deadline_ms)
{
    struct timespec ts;
#ifdef __linux__ // the cond waits on CLOCK_MONOTONIC (vfwd_q_init)
    ts.tv_sec = (time_t)(deadline_ms / 1000);
    ts.tv_nsec = (long)(deadline_ms % 1000) * 1000000L;
#else // the console's cond clock is CLOCK_REALTIME: wait the same span from now on that clock
    const int64_t left = deadline_ms - vfwd_mono_ms();
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(left / 1000);
    ts.tv_nsec += (long)(left % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
#endif
    pthread_cond_timedwait(&q->cv, &q->mu, &ts);
}

// The subscriber's read: subscribes user (another user than before: the queue is emptied and the
// next unit starts a new generation), then copies the records with seq > after, whole, oldest
// first, as many as fit in cap. Waits up to wait_ms for the first one. Returns the bytes copied
// (0: nothing newer). *records: how many. after beyond the queue's last seq (the core restarted
// under the app's cursor) reads from the oldest.
static inline size_t vfwd_q_read(vfwd_queue *q, const char *user, uint64_t after, int wait_ms, int need_key,
                                 uint8_t *dst, size_t cap, unsigned *records)
{
    *records = 0;
    if (wait_ms < 0)
        wait_ms = 0;
    if (wait_ms > VFWD_WAIT_MAX_MS)
        wait_ms = VFWD_WAIT_MAX_MS;
    pthread_mutex_lock(&q->mu);
    const int64_t now = vfwd_mono_ms();
    if (strcmp(q->user, user) != 0) {
        vfwd_q_clear_locked(q);
        snprintf(q->user, sizeof q->user, "%s", user);
        q->gen++;
        q->restart_pending = 1;
        q->last_source = 0;
    }
    q->sub_ms = now;
    if (need_key)
        q->want_key = 1;
    q->reads++;
    if (after > q->seq)
        after = 0;
    const int64_t deadline = now + wait_ms;
    for (;;) {
        const int newer = q->count && q->e[(q->head + q->count - 1) % VFWD_Q_SLOTS].seq > after;
        if (newer || vfwd_mono_ms() >= deadline || !strcmp(q->user, "") || strcmp(q->user, user) != 0)
            break;
        vfwd_q_wait_locked(q, deadline);
    }
    size_t out = 0;
    for (unsigned k = 0; k < q->count; k++) {
        const vfwd_entry *e = &q->e[(q->head + k) % VFWD_Q_SLOTS];
        if (e->seq <= after)
            continue;
        if (out + e->len > cap)
            break;
        memcpy(dst + out, e->rec, e->len);
        out += e->len;
        (*records)++;
    }
    q->sub_ms = vfwd_mono_ms();
    q->bytes_read += out;
    q->empty_reads += out == 0;
    pthread_mutex_unlock(&q->mu);
    return out;
}

// The producer knows units were lost before the next one (an RTP sequence jump between units, a
// unit DAVE could not open): the next record carries VFWD_FLAG_GAP.
static inline void vfwd_q_mark_gap(vfwd_queue *q)
{
    pthread_mutex_lock(&q->mu);
    q->gap_pending = 1;
    pthread_mutex_unlock(&q->mu);
}

// The video thread: 1 once after the subscriber asked for a keyframe.
static inline int vfwd_q_take_want_key(vfwd_queue *q)
{
    pthread_mutex_lock(&q->mu);
    const int w = q->want_key;
    q->want_key = 0;
    pthread_mutex_unlock(&q->mu);
    return w;
}
