// SPDX-License-Identifier: AGPL-3.0-or-later
// Decrypted H.264 access units from the core to the app, for the app's hardware decoder
// (deliverables-33/ARCHITECTURE.md; prefs video_hwdec). Pure, header-only C (static inline),
// included by the core (src/voice_audio.c, src/web.c) and by the app (app/src/discord/vdec_hw.hpp),
// so both ends share one definition. No allocation, no locks, no clock.
//
// Why: the hardware decoder (libSceVideodec2) works only in the registered title's process (the
// app); the core is an elfldr payload and cannot use it. So with video_hwdec on, the core forwards
// the units it already reassembled and opened (RTP depacketizer, then DAVE: video_sink in
// voice_audio.c) instead of only decoding them in software, and the app decodes them.
//
// Transport: the core's loopback HTTP server, local peers only, with the core key, like
// GET /api/video_frame. One GET is one batch of whole records:
//   GET /api/video_au?user=<id>&after=<seq>[&wait=<ms>][&max=<bytes>][&need_key=1]
//     200  application/octet-stream: one or more records (below), oldest first, all with seq > after
//     204  nothing newer within wait ms (a long poll, at most VFWD_WAIT_MAX_MS)
//     409  prefs video_hwdec is 0
// The first GET for a user subscribes it: the core copies that user's units from then on (and only
// that user's: one subscriber). No GET for VFWD_SUB_TIMEOUT_MS ends the subscription.
//
// Record, little-endian, VFWD_HEADER = 40 bytes, then au_len bytes of Annex-B:
//   0  u32 magic "DVA1"   4  u32 au_len       8  u64 seq (1, 2, ... per core run, never reused)
//  16  u64 at_us (the core's CLOCK_MONOTONIC when it forwarded the unit: the latency's start)
//  24  u32 rtp_ts (90 kHz)  28 u16 flags  30 u16 reserved (0)  32 u32 gen (stream generation)
//  36  u16 width  38 u16 height   (from the SPS of a keyframe; 0 when the unit has none)
// flags: VFWD_FLAG_KEY an IDR unit (SPS/PPS in front), VFWD_FLAG_GAP the core dropped units just
// before this one, VFWD_FLAG_RESTART a new stream (another SSRC or source: reset the decoder),
// VFWD_FLAG_EOS the stream ended (au_len 0: flush the decoder).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define VFWD_MAGIC "DVA1"
#define VFWD_HEADER 40
#define VFWD_MAX_AU (4u << 20)        // a unit larger than this is not forwarded (a gap instead)
#define VFWD_SUB_TIMEOUT_MS 2000      // a subscriber that has not asked this long is gone
#define VFWD_WAIT_MAX_MS 200          // the longest a GET may wait for a unit
#define VFWD_BATCH_MAX (8u << 20)     // the most one GET returns
#define VFWD_SYNTH_USER "1"           // the core's synthetic source (prefs video_hwdec_synth)

#define VFWD_FLAG_KEY 1u
#define VFWD_FLAG_GAP 2u
#define VFWD_FLAG_RESTART 4u
#define VFWD_FLAG_EOS 8u
#define VFWD_FLAG_ALL (VFWD_FLAG_KEY | VFWD_FLAG_GAP | VFWD_FLAG_RESTART | VFWD_FLAG_EOS)

typedef struct {
    uint32_t au_len;
    uint64_t seq;
    uint64_t at_us;
    uint32_t rtp_ts;
    unsigned flags;
    uint32_t gen;
    unsigned width, height;
} vfwd_hdr;

static inline void vfwd_w16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void vfwd_w32(uint8_t *p, uint32_t v) { vfwd_w16(p, v & 0xffff); vfwd_w16(p + 2, v >> 16); }
static inline void vfwd_w64(uint8_t *p, uint64_t v) { vfwd_w32(p, (uint32_t)v); vfwd_w32(p + 4, (uint32_t)(v >> 32)); }
static inline unsigned vfwd_r16(const uint8_t *p) { return (unsigned)p[0] | (unsigned)p[1] << 8; }
static inline uint32_t vfwd_r32(const uint8_t *p) { return (uint32_t)vfwd_r16(p) | (uint32_t)vfwd_r16(p + 2) << 16; }
static inline uint64_t vfwd_r64(const uint8_t *p) { return (uint64_t)vfwd_r32(p) | (uint64_t)vfwd_r32(p + 4) << 32; }

static inline void vfwd_put_header(uint8_t *p, const vfwd_hdr *h)
{
    memcpy(p, VFWD_MAGIC, 4);
    vfwd_w32(p + 4, h->au_len);
    vfwd_w64(p + 8, h->seq);
    vfwd_w64(p + 16, h->at_us);
    vfwd_w32(p + 24, h->rtp_ts);
    vfwd_w16(p + 28, h->flags & VFWD_FLAG_ALL);
    vfwd_w16(p + 30, 0);
    vfwd_w32(p + 32, h->gen);
    vfwd_w16(p + 36, h->width > 65535 ? 0 : h->width);
    vfwd_w16(p + 38, h->height > 65535 ? 0 : h->height);
}

enum {
    VFWD_OK = 0,
    VFWD_E_MAGIC = -1,    // not a record: the stream cannot be resynchronised (drop the batch)
    VFWD_E_FLAGS = -2,    // unknown flag bits or a non-zero reserved field
    VFWD_E_TOO_BIG = -3,  // au_len over VFWD_MAX_AU or the reader's buffer
    VFWD_E_EMPTY = -4,    // au_len 0 without VFWD_FLAG_EOS (or EOS with a payload)
};

// Checks and decodes one header (VFWD_HEADER bytes). cap: the reader's payload buffer.
static inline int vfwd_get_header(const uint8_t *p, size_t cap, vfwd_hdr *h)
{
    if (memcmp(p, VFWD_MAGIC, 4) != 0)
        return VFWD_E_MAGIC;
    h->au_len = vfwd_r32(p + 4);
    h->seq = vfwd_r64(p + 8);
    h->at_us = vfwd_r64(p + 16);
    h->rtp_ts = vfwd_r32(p + 24);
    h->flags = vfwd_r16(p + 28);
    h->gen = vfwd_r32(p + 32);
    h->width = vfwd_r16(p + 36);
    h->height = vfwd_r16(p + 38);
    if ((h->flags & ~VFWD_FLAG_ALL) || vfwd_r16(p + 30) != 0)
        return VFWD_E_FLAGS;
    if (h->au_len > VFWD_MAX_AU || h->au_len > cap)
        return VFWD_E_TOO_BIG;
    if ((h->au_len == 0) != ((h->flags & VFWD_FLAG_EOS) != 0))
        return VFWD_E_EMPTY;
    return VFWD_OK;
}

// ---- the reader: records out of a byte stream that may arrive in any pieces -----------------
// The caller owns the payload buffer (cap bytes, at least the largest unit it accepts).
typedef struct {
    uint8_t head[VFWD_HEADER];
    size_t head_have;
    vfwd_hdr hdr;
    uint8_t *buf;
    size_t cap;
    size_t body_have;
    int in_body;
    int error; // sticky: the first error; nothing more is parsed until vfwd_reader_reset
} vfwd_reader;

static inline void vfwd_reader_init(vfwd_reader *r, uint8_t *buf, size_t cap)
{
    memset(r, 0, sizeof *r);
    r->buf = buf;
    r->cap = cap;
}
// A new batch (a new GET): any half record is forgotten, and so is an error.
static inline void vfwd_reader_reset(vfwd_reader *r)
{
    r->head_have = r->body_have = 0;
    r->in_body = 0;
    r->error = VFWD_OK;
}
// 1 when not between records (a batch may end here).
static inline int vfwd_reader_idle(const vfwd_reader *r)
{
    return !r->error && !r->in_body && r->head_have == 0;
}

// Consumes up to n bytes. Returns 1 with *h and the payload (r->buf, h->au_len bytes) when a record
// is complete, 0 when every byte was taken and more are needed, or a VFWD_E_* (sticky). *used: the
// bytes taken this call (call again with the rest after a 1).
static inline int vfwd_reader_feed(vfwd_reader *r, const uint8_t *p, size_t n, size_t *used, vfwd_hdr *h)
{
    size_t i = 0;
    *used = 0;
    if (r->error)
        return r->error;
    while (i < n || (r->in_body && r->body_have == r->hdr.au_len)) {
        if (!r->in_body) {
            size_t take = VFWD_HEADER - r->head_have;
            if (take > n - i)
                take = n - i;
            memcpy(r->head + r->head_have, p + i, take);
            r->head_have += take;
            i += take;
            if (r->head_have < VFWD_HEADER)
                break;
            const int rc = vfwd_get_header(r->head, r->cap, &r->hdr);
            if (rc != VFWD_OK) {
                r->error = rc;
                *used = i;
                return rc;
            }
            r->in_body = 1;
            r->body_have = 0;
        }
        size_t take = r->hdr.au_len - r->body_have;
        if (take > n - i)
            take = n - i;
        if (take)
            memcpy(r->buf + r->body_have, p + i, take);
        r->body_have += take;
        i += take;
        if (r->body_have == r->hdr.au_len) {
            *h = r->hdr;
            r->in_body = 0;
            r->head_have = 0;
            *used = i;
            return 1;
        }
    }
    *used = i;
    return 0;
}

// ---- the consumer's sequencing: what to do with each record ---------------------------------
// One per decoder. A reference chain survives only consecutive units of one generation; anything
// else waits for the next keyframe (and the caller asks the core for one: need_key=1).
enum {
    VFWD_DO_DROP = 0,      // skip it (a duplicate, or a P unit while waiting for a keyframe)
    VFWD_DO_DECODE = 1,    // feed it to the decoder
    VFWD_DO_RESET = 2,     // first flush (drain) and reset the decoder: a new stream
    VFWD_DO_FLUSH = 4,     // the stream ended: drain the decoder's last picture
};
typedef struct {
    uint64_t last_seq;     // 0 before the first record
    uint32_t gen;
    int have_gen;
    int need_key;          // waiting for a keyframe
    unsigned gaps;         // sequence jumps and core-flagged gaps
    unsigned restarts;     // new generations (or RESTART flags)
    unsigned dropped;      // units skipped while waiting for a keyframe
    unsigned duplicates;   // units not newer than the last
    unsigned eos;
} vfwd_follow;

static inline void vfwd_follow_init(vfwd_follow *f)
{
    memset(f, 0, sizeof *f);
    f->need_key = 1;
}

static inline int vfwd_follow_next(vfwd_follow *f, const vfwd_hdr *h)
{
    int act = 0;
    if (!f->have_gen || h->gen != f->gen || (h->flags & VFWD_FLAG_RESTART)) {
        if (f->have_gen) // the very first record needs no reset: the decoder is fresh
            act |= VFWD_DO_RESET;
        f->restarts += f->have_gen ? 1u : 0u;
        f->have_gen = 1;
        f->gen = h->gen;
        f->need_key = 1;
    } else if (h->seq <= f->last_seq) {
        f->duplicates++;
        return VFWD_DO_DROP;
    } else if (h->seq != f->last_seq + 1 || (h->flags & VFWD_FLAG_GAP)) {
        f->gaps++;
        f->need_key = 1;
    }
    f->last_seq = h->seq;
    if (h->flags & VFWD_FLAG_EOS) {
        f->eos++;
        f->need_key = 1;
        return act | VFWD_DO_FLUSH;
    }
    if (f->need_key && !(h->flags & VFWD_FLAG_KEY)) {
        f->dropped++;
        return act; // DROP, possibly after a RESET
    }
    f->need_key = 0;
    return act | VFWD_DO_DECODE;
}

// ---- splitting an Annex-B file into access units (the core's synthetic source) -------------
// For streams with one slice per picture (what x264 writes with the default slice settings): a
// unit starts at an AUD (9), an SPS (7), or a slice (1, 5) when the unit so far already has a
// slice (and an SEI or PPS after a slice). Returns the unit's length from p (the start of a
// start code); n when the rest is one unit, 0 when n is 0.
static inline size_t vfwd_split_next(const uint8_t *p, size_t n)
{
    int have_slice = 0;
    size_t i = 0;
    while (i + 3 < n) {
        if (!(p[i] == 0 && p[i + 1] == 0 && (p[i + 2] == 1 || (p[i + 2] == 0 && i + 3 < n && p[i + 3] == 1)))) {
            i++;
            continue;
        }
        const size_t sc = p[i + 2] == 1 ? 3 : 4;
        if (i + sc >= n)
            break;
        const unsigned type = p[i + sc] & 0x1f;
        // After a slice, any of these begins the next picture's unit (one slice per picture).
        if (have_slice && (type == 9 || type == 7 || type == 8 || type == 6 || type == 1 || type == 5))
            return i;
        if (type == 1 || type == 5)
            have_slice = 1;
        i += sc + 1;
    }
    return n;
}
