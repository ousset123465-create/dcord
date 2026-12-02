// SPDX-License-Identifier: AGPL-3.0-or-later
// Decoded video from the core to the app (docs/INAPP-VIDEO-PLAYER-DESIGN.md, Phase 2b): the
// wire format of GET /api/video_frame, the core-side downscale, and the app-side NV12 -> RGBA
// conversion. Pure, header-only C (static inline), included by the core (src/web.c) and by the
// app (app/src/discord/client.cpp, as custom_build.hpp includes src/build_id.h), so both ends
// share one definition. No allocation, no locks, no clock.
//
// Transport: the core's loopback HTTP server. Request bodies are capped at 16 KB but replies are
// not; a frame is one GET reply. The audio link (127.0.0.1:9042) is a raw key-then-PCM stream
// with no framing, so video does not ride it.
//
//   GET /api/video_frame?user=<id>&after=<seq>[&max_w=640&max_h=360][&q=720|1080]
//     200  application/octet-stream: VFRAME_HEADER bytes (below), then the NV12 payload
//     204  nothing newer than after (or paced: at most one frame per VFRAME_MIN_INTERVAL_MS)
//     404  no decoder for that user (no camera, not decoded, or the stream ended)
//     409  prefs video_decode is 0: decoding is off
//
// Size: the core never sends the decoded picture as is. It box-downsamples by the smallest
// integer factor f that fits max_w x max_h (default 640x360, never above VFRAME_SEND_MAX_*):
// 1280x720 -> f 2 -> 640x360, 1920x1080 -> f 3 -> 640x360, 320x180 -> f 1 (unchanged). For the
// viewer's larger bounds there is one more step, two thirds: 1920x1080 -> 1280x720 (f 2 would
// give 960x540).
// NV12 is YUV 4:2:0 (as I420, the chroma only interleaved), so the payload is w*h*1.5 bytes:
// 640x360 = 345,600 + 40 header = 345,640 bytes a frame (5.2 MB/s at the 15 fps cap). Only the one
// stream open in the viewer may be larger (video_watch.h): 1280x720 = 1,382,400 (20.7 MB/s),
// 1920x1080 = 3,110,400 (46.7 MB/s) at 15 fps. Tiles stay at VFRAME_TILE_MAX_* or less.
//
// Header, little-endian, VFRAME_HEADER = 40 bytes:
//   0  u32 magic "DVF1"          4  u16 width       6  u16 height
//   8  u16 y_stride             10  u16 uv_stride  12  u8 format (1 NV12)  13  u8 flags
//  14  u16 reserved (0)         16  u16 src_width  18  u16 src_height
//  20  u64 seq                  28  i64 at_ms      36  u32 payload bytes
// Which way up (video_orient.h): the payload is always upright. The core turns the picture while it
// downscales, so every reader, the grid tiles and the expanded
// view alike, gets the right aspect without code of its own; src_width/src_height are upright too.
// flags say what was done: bits 2-3 the quarter turns clockwise, bit 4 the mirror, bit 5
// VFRAME_FLAG_UPRIGHT when already applied. A reader that finds an orientation WITHOUT that bit
// must apply it itself (vframe_orient_todo; a shader or texture coordinates will do).
// A portrait picture is fitted into the bound turned on its side (360x640 for 640x360): as many
// pixels, the same payload limit.
// Payload: Y height rows of y_stride bytes, then ceil(height/2) rows of uv_stride bytes of
// interleaved CbCr (2 * ceil(width/2) used bytes a row).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "video_orient.h"

#define VFRAME_MAGIC_0 'D'
#define VFRAME_MAGIC_1 'V'
#define VFRAME_MAGIC_2 'F'
#define VFRAME_MAGIC_3 '1'
#define VFRAME_HEADER 40
#define VFRAME_FORMAT_NV12 1
#define VFRAME_FLAG_KEYFRAME 1u
#define VFRAME_FLAG_SCALED 2u    // the payload is smaller than the decoded picture
#define VFRAME_FLAG_ORIENT_SHIFT 2
#define VFRAME_FLAG_ORIENT (VORIENT_MASK << VFRAME_FLAG_ORIENT_SHIFT)
#define VFRAME_FLAG_UPRIGHT 32u  // the orientation above is applied to the payload already
// vframe_build_reply's picture argument and the ring's "keyframe" (vdec_ring_info): bit 0 an IDR,
// bits 1-3 the orientation still to apply. A plain 0 or 1 is an upright picture, as before.
#define VFRAME_PIC(key, orient) (((key) ? 1 : 0) | (int)(((unsigned)(orient) & VORIENT_MASK) << 1))
#define VFRAME_PIC_KEY(pic) ((pic) & 1)
#define VFRAME_PIC_ORIENT(pic) (((unsigned)(pic) >> 1) & VORIENT_MASK)
#define VFRAME_MAX_W 1920        // the decoder's own bound (video_decode.h VDEC_MAX_W/H)
#define VFRAME_MAX_H 1088
#define VFRAME_SEND_MAX_W 1920   // never more is sent to the app, whatever it asks (the viewer)
#define VFRAME_SEND_MAX_H 1088   // 1080p streams are 1088 rows when their crop is not applied
#define VFRAME_TILE_MAX_W 640    // a request that names no bound, and the most a tile gets
#define VFRAME_TILE_MAX_H 360
#define VFRAME_MIN_W 16          // the smallest max_w/max_h a request may ask for
#define VFRAME_MIN_H 16
#define VFRAME_MIN_INTERVAL_MS 67 // 15 fps to the app at most (1000/15 = 66.7), whatever the source rate
// The largest payload a reader must accept: the send cap, plus slack for odd sizes (4.2 MB).
#define VFRAME_MAX_PAYLOAD ((size_t)VFRAME_SEND_MAX_W * VFRAME_SEND_MAX_H * 2)

typedef struct {
    unsigned width, height;          // the picture in the payload
    unsigned y_stride, uv_stride;    // bytes a row
    unsigned format, flags;          // VFRAME_FORMAT_NV12; VFRAME_FLAG_*
    unsigned src_width, src_height;  // what the decoder gave
    uint64_t seq;                    // the ring's picture number (vdec_ring_info.seq)
    int64_t at_ms;                   // the core's monotonic clock at decode
    uint32_t payload;                // bytes after the header
} vframe_header;

enum {
    VFRAME_OK = 0,
    VFRAME_E_SHORT = -1,    // fewer bytes than the header
    VFRAME_E_MAGIC = -2,
    VFRAME_E_FORMAT = -3,
    VFRAME_E_SIZE = -4,     // width/height 0 or over VFRAME_MAX_W/H
    VFRAME_E_STRIDE = -5,   // a stride shorter than its row
    VFRAME_E_PAYLOAD = -6,  // payload field does not match the strides, or bytes missing
    VFRAME_E_TOO_BIG = -7,  // payload over the reader's limit
};

static inline unsigned vframe_half(unsigned v) { return (v + 1) / 2; }
// The decoder's bound either way round: 1920x1088 or 1088x1920 (a payload may be a full portrait).
static inline int vframe_source_ok(unsigned w, unsigned h)
{
    const unsigned lo = w < h ? w : h, hi = w < h ? h : w;
    return lo && hi <= VFRAME_MAX_W && lo <= VFRAME_MAX_H;
}

// Bytes of an NV12 payload with these strides; 0 when the geometry is invalid.
static inline size_t vframe_payload_size(unsigned w, unsigned h, unsigned y_stride, unsigned uv_stride)
{
    if (!vframe_source_ok(w, h))
        return 0;
    if (y_stride < w || uv_stride < 2 * vframe_half(w) || y_stride > 65535 || uv_stride > 65535)
        return 0;
    return (size_t)y_stride * h + (size_t)uv_stride * vframe_half(h);
}

static inline void vframe_put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void vframe_put32(uint8_t *p, uint32_t v) { vframe_put16(p, v & 0xffff); vframe_put16(p + 2, v >> 16); }
static inline void vframe_put64(uint8_t *p, uint64_t v) { vframe_put32(p, (uint32_t)v); vframe_put32(p + 4, (uint32_t)(v >> 32)); }
static inline unsigned vframe_get16(const uint8_t *p) { return (unsigned)p[0] | (unsigned)p[1] << 8; }
static inline uint32_t vframe_get32(const uint8_t *p) { return (uint32_t)vframe_get16(p) | (uint32_t)vframe_get16(p + 2) << 16; }
static inline uint64_t vframe_get64(const uint8_t *p) { return (uint64_t)vframe_get32(p) | (uint64_t)vframe_get32(p + 4) << 32; }

// Writes h as VFRAME_HEADER bytes. VFRAME_OK, or an error when h is not a valid NV12 frame
// (its payload field must equal vframe_payload_size).
static inline int vframe_header_encode(const vframe_header *h, uint8_t out[VFRAME_HEADER])
{
    if (h->format != VFRAME_FORMAT_NV12)
        return VFRAME_E_FORMAT;
    if (!vframe_source_ok(h->width, h->height))
        return VFRAME_E_SIZE;
    const size_t want = vframe_payload_size(h->width, h->height, h->y_stride, h->uv_stride);
    if (!want)
        return VFRAME_E_STRIDE;
    if (want != h->payload)
        return VFRAME_E_PAYLOAD;
    memset(out, 0, VFRAME_HEADER);
    out[0] = VFRAME_MAGIC_0, out[1] = VFRAME_MAGIC_1, out[2] = VFRAME_MAGIC_2, out[3] = VFRAME_MAGIC_3;
    vframe_put16(out + 4, h->width);
    vframe_put16(out + 6, h->height);
    vframe_put16(out + 8, h->y_stride);
    vframe_put16(out + 10, h->uv_stride);
    out[12] = (uint8_t)h->format;
    out[13] = (uint8_t)h->flags;
    vframe_put16(out + 16, h->src_width > 65535 ? 65535 : h->src_width);
    vframe_put16(out + 18, h->src_height > 65535 ? 65535 : h->src_height);
    vframe_put64(out + 20, h->seq);
    vframe_put64(out + 28, (uint64_t)h->at_ms);
    vframe_put32(out + 36, h->payload);
    return VFRAME_OK;
}

// Reads a reply body: n bytes at p (header + payload). max_payload: the reader's limit
// (VFRAME_MAX_PAYLOAD). VFRAME_OK fills *h; the payload is then at p + VFRAME_HEADER.
static inline int vframe_header_decode(const uint8_t *p, size_t n, size_t max_payload, vframe_header *h)
{
    if (!p || n < VFRAME_HEADER)
        return VFRAME_E_SHORT;
    if (p[0] != VFRAME_MAGIC_0 || p[1] != VFRAME_MAGIC_1 || p[2] != VFRAME_MAGIC_2 || p[3] != VFRAME_MAGIC_3)
        return VFRAME_E_MAGIC;
    vframe_header r;
    r.width = vframe_get16(p + 4);
    r.height = vframe_get16(p + 6);
    r.y_stride = vframe_get16(p + 8);
    r.uv_stride = vframe_get16(p + 10);
    r.format = p[12];
    r.flags = p[13];
    r.src_width = vframe_get16(p + 16);
    r.src_height = vframe_get16(p + 18);
    r.seq = vframe_get64(p + 20);
    r.at_ms = (int64_t)vframe_get64(p + 28);
    r.payload = vframe_get32(p + 36);
    if (r.format != VFRAME_FORMAT_NV12)
        return VFRAME_E_FORMAT;
    if (!vframe_source_ok(r.width, r.height))
        return VFRAME_E_SIZE;
    const size_t want = vframe_payload_size(r.width, r.height, r.y_stride, r.uv_stride);
    if (!want)
        return VFRAME_E_STRIDE;
    if (want != r.payload)
        return VFRAME_E_PAYLOAD;
    if (r.payload > max_payload)
        return VFRAME_E_TOO_BIG;
    if (n - VFRAME_HEADER < r.payload)
        return VFRAME_E_PAYLOAD;
    *h = r;
    return VFRAME_OK;
}

// The orientation a reader must still apply (video_orient.h): 0 once the core turned the picture.
static inline unsigned vframe_orient_todo(const vframe_header *h)
{
    return (h->flags & VFRAME_FLAG_UPRIGHT) ? 0 : (h->flags & VFRAME_FLAG_ORIENT) >> VFRAME_FLAG_ORIENT_SHIFT;
}

// The request's bound, clamped: 0 (absent) gives the default, a tile's; anything else is kept
// within [VFRAME_MIN_*, VFRAME_SEND_MAX_*].
static inline void vframe_clamp_bound(unsigned *max_w, unsigned *max_h)
{
    if (!*max_w) *max_w = VFRAME_TILE_MAX_W;
    if (!*max_h) *max_h = VFRAME_TILE_MAX_H;
    if (*max_w > VFRAME_SEND_MAX_W) *max_w = VFRAME_SEND_MAX_W;
    if (*max_h > VFRAME_SEND_MAX_H) *max_h = VFRAME_SEND_MAX_H;
    if (*max_w < VFRAME_MIN_W) *max_w = VFRAME_MIN_W;
    if (*max_h < VFRAME_MIN_H) *max_h = VFRAME_MIN_H;
}

// The smallest integer factor f >= 1 with sw/f <= max_w and sh/f <= max_h.
static inline unsigned vframe_scale_factor(unsigned sw, unsigned sh, unsigned max_w, unsigned max_h)
{
    if (!max_w || !max_h)
        return 1;
    unsigned f = (sw + max_w - 1) / max_w;
    const unsigned fh = (sh + max_h - 1) / max_h;
    if (fh > f) f = fh;
    return f ? f : 1;
}

static inline void vframe_scaled_size(unsigned sw, unsigned sh, unsigned f, unsigned *dw, unsigned *dh)
{
    if (!f) f = 1;
    *dw = sw / f ? sw / f : 1;
    *dh = sh / f ? sh / f : 1;
}

// The bound for a decoded sw x sh picture that will be turned by orient: the upright picture must
// fit max_w x max_h, or that box on its side when the upright picture is portrait. The result is
// the bound for the picture as decoded, where the factor is taken.
static inline void vframe_bound_for(unsigned sw, unsigned sh, unsigned orient, unsigned *max_w, unsigned *max_h)
{
    unsigned uw, uh, bw = *max_w, bh = *max_h;
    vorient_size(orient, sw, sh, &uw, &uh);
    if (uh > uw && bw > bh) { // portrait: the box on its side
        const unsigned t = bw;
        bw = bh, bh = t;
    }
    *max_w = vorient_swaps(orient) ? bh : bw;
    *max_h = vorient_swaps(orient) ? bw : bh;
}

// Box downsample of a tight NV12 picture (video_decode.h layout: strides w and 2*ceil(w/2)) by
// the integer factor f into a tight NV12 picture of dw x dh = vframe_scaled_size(sw, sh, f).
// Each output luma is the rounded mean of its f x f source block; each output CbCr pair the
// rounded mean of the f x f block of source chroma pairs (clamped at the edge). f 1 copies.
// orient (video_orient.h): written turned and mirrored; a quarter turn makes dst dh x dw.
static inline void vframe_downscale_nv12_oriented(const uint8_t *src, unsigned sw, unsigned sh, unsigned f,
                                                  unsigned orient, uint8_t *dst)
{
    unsigned dw, dh;
    if (!f) f = 1;
    vframe_scaled_size(sw, sh, f, &dw, &dh);
    const unsigned scw = vframe_half(sw), sch = vframe_half(sh);
    const unsigned dcw = vframe_half(dw), dch = vframe_half(dh);
    const uint8_t *suv = src + (size_t)sw * sh;
    uint8_t *duv = dst + (size_t)dw * dh;
    orient &= VORIENT_MASK;
    const unsigned ow = vorient_swaps(orient) ? dh : dw, ocw = vorient_swaps(orient) ? dch : dcw;
    unsigned ux, uy;
    if (f == 1 && !orient) {
        memcpy(dst, src, (size_t)sw * sh + (size_t)2 * scw * sch);
        return;
    }
    const unsigned n = f * f;
    for (unsigned y = 0; y < dh; y++)
        for (unsigned x = 0; x < dw; x++) {
            unsigned sum = 0;
            for (unsigned j = 0; j < f; j++) {
                const uint8_t *row = src + (size_t)(y * f + j) * sw + (size_t)x * f;
                for (unsigned i = 0; i < f; i++)
                    sum += row[i];
            }
            vorient_map(orient, dw, dh, x, y, &ux, &uy);
            dst[(size_t)uy * ow + ux] = (uint8_t)((sum + n / 2) / n);
        }
    for (unsigned y = 0; y < dch; y++)
        for (unsigned x = 0; x < dcw; x++) {
            unsigned su = 0, sv = 0, cnt = 0;
            for (unsigned j = 0; j < f; j++) {
                unsigned sy = y * f + j;
                if (sy >= sch) sy = sch - 1;
                for (unsigned i = 0; i < f; i++) {
                    unsigned sx = x * f + i;
                    if (sx >= scw) sx = scw - 1;
                    const uint8_t *c = suv + (size_t)sy * 2 * scw + (size_t)sx * 2;
                    su += c[0], sv += c[1], cnt++;
                }
            }
            vorient_map(orient, dcw, dch, x, y, &ux, &uy);
            duv[(size_t)uy * 2 * ocw + (size_t)ux * 2] = (uint8_t)((su + cnt / 2) / cnt);
            duv[(size_t)uy * 2 * ocw + (size_t)ux * 2 + 1] = (uint8_t)((sv + cnt / 2) / cnt);
        }
}
// Two thirds each way: every 3x3 source block becomes 2x2. An output pixel covers 1.5 source
// pixels, the whole one weighted 2 and the shared one 1. Only for the viewer's bounds (over a
// tile's), where factor 2 would throw away a 1080p source's 720p.
static inline int vframe_two_thirds(unsigned sw, unsigned sh, unsigned max_w, unsigned max_h)
{
    return (max_w > VFRAME_TILE_MAX_W || max_h > VFRAME_TILE_MAX_W) &&
           vframe_scale_factor(sw, sh, max_w, max_h) == 2 && sw >= 3 && sh >= 3 && sw * 2 / 3 <= max_w &&
           sh * 2 / 3 <= max_h;
}
static inline void vframe_two_thirds_plane_(const uint8_t *src, unsigned sw, unsigned sh, unsigned comps, unsigned dw,
                                            unsigned dh, unsigned orient, uint8_t *dst)
{
    const unsigned ow = vorient_swaps(orient) ? dh : dw;
    for (unsigned y = 0; y < dh; y++) {
        // The whole row (weight 2) and the shared one (weight 1), clamped at the edge.
        unsigned ya = y / 2 * 3 + (y & 1 ? 2 : 0), yb = y / 2 * 3 + 1;
        if (ya >= sh) ya = sh - 1;
        if (yb >= sh) yb = sh - 1;
        const uint8_t *ra = src + (size_t)ya * sw * comps, *rb = src + (size_t)yb * sw * comps;
        for (unsigned x = 0; x < dw; x++) {
            unsigned xa = x / 2 * 3 + (x & 1 ? 2 : 0), xb = x / 2 * 3 + 1, ux = x, uy = y;
            if (xa >= sw) xa = sw - 1;
            if (xb >= sw) xb = sw - 1;
            if (orient)
                vorient_map(orient, dw, dh, x, y, &ux, &uy);
            uint8_t *d = dst + ((size_t)uy * ow + ux) * comps;
            for (unsigned k = 0; k < comps; k++)
                d[k] = (uint8_t)((4u * ra[xa * comps + k] + 2u * ra[xb * comps + k] + 2u * rb[xa * comps + k] +
                                  rb[xb * comps + k] + 4) / 9);
        }
    }
}
static inline void vframe_downscale_nv12_two_thirds(const uint8_t *src, unsigned sw, unsigned sh, unsigned orient,
                                                    uint8_t *dst)
{
    const unsigned dw = sw * 2 / 3, dh = sh * 2 / 3;
    orient &= VORIENT_MASK;
    vframe_two_thirds_plane_(src, sw, sh, 1, dw, dh, orient, dst);
    vframe_two_thirds_plane_(src + (size_t)sw * sh, vframe_half(sw), vframe_half(sh), 2, vframe_half(dw), vframe_half(dh),
                             orient, dst + (size_t)dw * dh);
}
// What a decoded sw x sh picture is sent as, before it is turned, for a bound from vframe_bound_for.
static inline void vframe_sent_size(unsigned sw, unsigned sh, unsigned max_w, unsigned max_h, unsigned *dw, unsigned *dh)
{
    if (vframe_two_thirds(sw, sh, max_w, max_h))
        *dw = sw * 2 / 3, *dh = sh * 2 / 3;
    else
        vframe_scaled_size(sw, sh, vframe_scale_factor(sw, sh, max_w, max_h), dw, dh);
}
static inline void vframe_downscale_nv12(const uint8_t *src, unsigned sw, unsigned sh, unsigned f, uint8_t *dst)
{
    vframe_downscale_nv12_oriented(src, sw, sh, f, 0, dst);
}

// The whole reply body for one decoded picture: header + payload (downscaled to fit max_w x
// max_h after vframe_clamp_bound). out must hold vframe_reply_bound(...) bytes. Returns the
// bytes written, 0 when the picture is invalid.
static inline size_t vframe_reply_bound(unsigned sw, unsigned sh, unsigned max_w, unsigned max_h)
{
    size_t most = 0;
    vframe_clamp_bound(&max_w, &max_h);
    if (!vframe_source_ok(sw, sh))
        return 0;
    for (unsigned orient = 0; orient < 2; orient++) { // enough for any orientation the picture turns out to have
        unsigned bw = max_w, bh = max_h, dw, dh;
        vframe_bound_for(sw, sh, orient, &bw, &bh);
        vframe_sent_size(sw, sh, bw, bh, &dw, &dh);
        const size_t p = vframe_payload_size(dw, dh, dw, 2 * vframe_half(dw));
        if (p > most)
            most = p;
    }
    return most ? VFRAME_HEADER + most : 0;
}
static inline size_t vframe_build_reply(const uint8_t *nv12, unsigned sw, unsigned sh, int picture, uint64_t seq,
                                        int64_t at_ms, unsigned max_w, unsigned max_h, uint8_t *out, size_t cap)
{
    const unsigned orient = VFRAME_PIC_ORIENT(picture);
    if (!nv12 || !vframe_source_ok(sw, sh))
        return 0;
    vframe_clamp_bound(&max_w, &max_h);
    vframe_bound_for(sw, sh, orient, &max_w, &max_h);
    const unsigned f = vframe_scale_factor(sw, sh, max_w, max_h);
    vframe_header h;
    memset(&h, 0, sizeof h);
    unsigned dw, dh;
    vframe_sent_size(sw, sh, max_w, max_h, &dw, &dh);
    vorient_size(orient, dw, dh, &h.width, &h.height);
    h.y_stride = h.width;
    h.uv_stride = 2 * vframe_half(h.width);
    h.format = VFRAME_FORMAT_NV12;
    h.flags = (VFRAME_PIC_KEY(picture) ? VFRAME_FLAG_KEYFRAME : 0) | (f > 1 ? VFRAME_FLAG_SCALED : 0) |
              (orient ? orient << VFRAME_FLAG_ORIENT_SHIFT | VFRAME_FLAG_UPRIGHT : 0);
    vorient_size(orient, sw, sh, &h.src_width, &h.src_height);
    h.seq = seq, h.at_ms = at_ms;
    const size_t p = vframe_payload_size(h.width, h.height, h.y_stride, h.uv_stride);
    if (!p || cap < VFRAME_HEADER + p)
        return 0;
    h.payload = (uint32_t)p;
    if (vframe_header_encode(&h, out) != VFRAME_OK)
        return 0;
    if (vframe_two_thirds(sw, sh, max_w, max_h))
        vframe_downscale_nv12_two_thirds(nv12, sw, sh, orient, out + VFRAME_HEADER);
    else
        vframe_downscale_nv12_oriented(nv12, sw, sh, f, orient, out + VFRAME_HEADER);
    return VFRAME_HEADER + p;
}

// BT.601 limited range (what WebRTC's H.264 camera streams signal, or leave unsaid) to RGBA8,
// alpha 255. rgba: w*h*4 bytes, top row first. Fixed point (x 1024).
static inline uint8_t vframe_clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
static inline void vframe_nv12_to_rgba(const uint8_t *y_plane, unsigned y_stride, const uint8_t *uv_plane,
                                       unsigned uv_stride, unsigned w, unsigned h, uint8_t *rgba)
{
    for (unsigned y = 0; y < h; y++) {
        const uint8_t *yr = y_plane + (size_t)y * y_stride;
        const uint8_t *cr = uv_plane + (size_t)(y / 2) * uv_stride;
        uint8_t *o = rgba + (size_t)y * w * 4;
        for (unsigned x = 0; x < w; x++) {
            const int c = 1192 * ((int)yr[x] - 16);    // 1.164
            const int u = (int)cr[(x / 2) * 2] - 128;
            const int v = (int)cr[(x / 2) * 2 + 1] - 128;
            o[0] = vframe_clamp8((c + 1634 * v + 512) >> 10);            // 1.596
            o[1] = vframe_clamp8((c - 401 * u - 833 * v + 512) >> 10);   // 0.392, 0.813
            o[2] = vframe_clamp8((c + 2066 * u + 512) >> 10);            // 2.017
            o[3] = 255;
            o += 4;
        }
    }
}

// The core's backstop of the 15 fps cap, per watched user: 1 when a frame may be sent now.
// last_ms < 0: none sent yet.
static inline int vframe_pace_ok(int64_t last_ms, int64_t now_ms, int64_t interval_ms)
{
    return last_ms < 0 || now_ms - last_ms >= interval_ms || now_ms < last_ms;
}
