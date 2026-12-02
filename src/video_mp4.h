// SPDX-License-Identifier: AGPL-3.0-or-later
// A small MP4 / MOV demuxer for videos posted in chats (the core's FFmpeg is built without
// avformat). Pure, header-only C over a whole file in memory; tests/video_file.c checks it.
//
// Reads what phones, Discord's own clients, OBS and x264 write: one moov with sample tables
// (ISO/IEC 14496-12), H.264 (avc1/avc3, avcC) and AAC (mp4a, esds), the first edit of an edit list,
// and the track matrix (a phone's "turn me", video_orient.h). Not read: fragmented files (moof),
// WebM, HEVC and AV1 pictures (the track is named in mp4_file.video_fourcc, nothing is decoded).
// Every offset and count is checked against the file: it is someone else's data.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "video_orient.h"

#define MP4_MAX_SAMPLES 500000u // per track: 2 h of 60 fps video

typedef struct {
    uint32_t off, size;
    int64_t dts_us, pts_us; // after the edit list, so both tracks start together
    int key;
} mp4_sample;

typedef struct {
    mp4_sample *s;
    unsigned n;
    char fourcc[5]; // the sample entry, "" no such track
    int supported;
    int64_t duration_us;
} mp4_track;

typedef struct {
    mp4_track video, audio;
    unsigned width, height; // as coded
    unsigned orient;        // video_orient.h, from the track matrix
    const uint8_t *avcc;    // into the file
    size_t avcc_len;
    unsigned nal_len;       // bytes of a NAL's length prefix
    const uint8_t *asc;     // AudioSpecificConfig, into the file
    size_t asc_len;
    unsigned rate, channels; // as the sample entry says (the decoder knows better)
} mp4_file;

static inline uint32_t mp4_u32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline unsigned mp4_u16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }
static inline uint64_t mp4_u64(const uint8_t *p) { return (uint64_t)mp4_u32(p) << 32 | mp4_u32(p + 4); }

typedef struct {
    const uint8_t *p;
    size_t n;
} mp4_box;

// The next box at *at inside b: its type and body. 0 at the end or on a bad size.
static inline int mp4_next(mp4_box b, size_t *at, char type[5], mp4_box *body)
{
    if (b.n < 8 || *at > b.n - 8)
        return 0;
    uint64_t size = mp4_u32(b.p + *at);
    size_t head = 8;
    memcpy(type, b.p + *at + 4, 4);
    type[4] = 0;
    if (size == 1) {
        if (b.n - *at < 16)
            return 0;
        size = mp4_u64(b.p + *at + 8);
        head = 16;
    } else if (size == 0) {
        size = b.n - *at;
    }
    if (size < head || size > b.n - *at)
        return 0;
    body->p = b.p + *at + head;
    body->n = (size_t)size - head;
    *at += (size_t)size;
    return 1;
}

static inline mp4_box mp4_find(mp4_box b, const char *want)
{
    size_t at = 0;
    char type[5];
    mp4_box body;
    while (mp4_next(b, &at, type, &body))
        if (!memcmp(type, want, 4))
            return body;
    return (mp4_box){NULL, 0};
}

// 1 for an MP4 / MOV: an ftyp box, or an old MOV that starts with moov, mdat, wide or free.
static inline int mp4_is(const uint8_t *p, size_t n)
{
    return p && n >= 16 && (!memcmp(p + 4, "ftyp", 4) || !memcmp(p + 4, "moov", 4) || !memcmp(p + 4, "mdat", 4) ||
                            !memcmp(p + 4, "wide", 4) || !memcmp(p + 4, "free", 4));
}

static inline unsigned mp4_orient(const uint8_t m[36])
{
    int a = (int32_t)mp4_u32(m), b = (int32_t)mp4_u32(m + 4), c = (int32_t)mp4_u32(m + 12), d = (int32_t)mp4_u32(m + 16);
#define MP4_SIGN(v) ((v) > 0x8000 ? 1 : (v) < -0x8000 ? -1 : 0)
    a = MP4_SIGN(a), b = MP4_SIGN(b), c = MP4_SIGN(c), d = MP4_SIGN(d);
#undef MP4_SIGN
    const int mirror = a * d - b * c < 0;
    if (mirror)
        a = -a, b = -b;
    return vorient_make(a > 0 ? 0 : b > 0 ? 1 : a < 0 ? 2 : b < 0 ? 3 : 0, mirror);
}

// AudioSpecificConfig out of an esds body.
static inline void mp4_esds(mp4_box e, mp4_file *f)
{
    size_t i = 4; // version, flags
    while (i + 2 <= e.n) {
        const unsigned tag = e.p[i++];
        size_t len = 0;
        for (int k = 0; k < 4 && i < e.n; k++) {
            const uint8_t b = e.p[i++];
            len = len << 7 | (b & 0x7f);
            if (!(b & 0x80))
                break;
        }
        if (tag == 3) { // ES: id, flags (no optional fields in practice)
            if (i + 3 > e.n || (e.p[i + 2] & 0xe0))
                return;
            i += 3;
        } else if (tag == 4) { // decoder config: object type 0x40 is MPEG-4 audio
            if (i + 13 > e.n || e.p[i] != 0x40)
                return;
            i += 13;
        } else if (tag == 5) {
            if (len && len <= e.n - i) {
                f->asc = e.p + i;
                f->asc_len = len;
            }
            return;
        } else {
            return;
        }
    }
}

static inline int mp4_samples(mp4_box stbl, size_t file_len, uint32_t timescale, int64_t start, mp4_track *t)
{
    const mp4_box stsz = mp4_find(stbl, "stsz"), stsc = mp4_find(stbl, "stsc"), stts = mp4_find(stbl, "stts"),
                  ctts = mp4_find(stbl, "ctts"), stss = mp4_find(stbl, "stss"), stco = mp4_find(stbl, "stco"),
                  co64 = mp4_find(stbl, "co64");
    const mp4_box co = stco.p ? stco : co64;
    const size_t cs = stco.p ? 4 : 8;
    if (stsz.n < 12 || stsc.n < 8 || stts.n < 8 || co.n < 8 || !timescale)
        return -1;
    const uint32_t fixed = mp4_u32(stsz.p + 4), n = mp4_u32(stsz.p + 8);
    const uint32_t n_sc = mp4_u32(stsc.p + 4), n_tt = mp4_u32(stts.p + 4), n_co = mp4_u32(co.p + 4);
    int cut = 0;
    const uint32_t n_ct = ctts.n >= 8 ? mp4_u32(ctts.p + 4) : 0, n_ss = stss.n >= 8 ? mp4_u32(stss.p + 4) : 0;
    if (!n || n > MP4_MAX_SAMPLES || (!fixed && (stsz.n - 12) / 4 < n) || !n_sc || (stsc.n - 8) / 12 < n_sc ||
        (stts.n - 8) / 8 < n_tt || (co.n - 8) / cs < n_co || (n_ct && (ctts.n - 8) / 8 < n_ct) ||
        (n_ss && (stss.n - 8) / 4 < n_ss))
        return -1;
    mp4_sample *s = calloc(n, sizeof *s);
    if (!s)
        return -1;
    unsigned i = 0;
    for (uint32_t c = 0, e = 0; c < n_co && i < n && !cut; c++) { // chunk c (from 0) uses the last run starting at or before it
        while (e + 1 < n_sc && mp4_u32(stsc.p + 8 + 12 * (size_t)(e + 1)) <= c + 1)
            e++;
        uint64_t off = cs == 4 ? mp4_u32(co.p + 8 + 4 * (size_t)c) : mp4_u64(co.p + 8 + 8 * (size_t)c);
        const uint32_t per = mp4_u32(stsc.p + 8 + 12 * (size_t)e + 4);
        for (uint32_t k = 0; k < per && i < n; k++, i++) {
            const uint32_t size = fixed ? fixed : mp4_u32(stsz.p + 12 + 4 * (size_t)i);
            if (off > file_len || size > file_len - off || off > UINT32_MAX) {
                cut = 1; // cut short: what came before still plays
                break;
            }
            s[i].off = (uint32_t)off;
            s[i].size = size;
            s[i].key = n_ss == 0;
            off += size;
        }
    }
    const unsigned have = i;
    if (!have) {
        free(s);
        return -1;
    }
    int64_t dts = 0, last = 0, end_us = 0;
    i = 0;
    for (uint32_t e = 0; e < n_tt && i < have; e++) {
        const uint32_t count = mp4_u32(stts.p + 8 + 8 * (size_t)e), delta = mp4_u32(stts.p + 12 + 8 * (size_t)e);
        for (uint32_t k = 0; k < count && i < have; k++, i++) {
            s[i].dts_us = dts;
            dts += delta;
            last = delta;
        }
    }
    for (; i < have; i++)
        s[i].dts_us = dts;
    unsigned at = 0;
    for (uint32_t e = 0; e < n_ct && at < have; e++) {
        const uint32_t count = mp4_u32(ctts.p + 8 + 8 * (size_t)e);
        const int32_t shift = (int32_t)mp4_u32(ctts.p + 12 + 8 * (size_t)e);
        for (uint32_t k = 0; k < count && at < have; k++, at++)
            s[at].pts_us = shift;
    }
    for (i = 0; i < have; i++) {
        const int64_t d = s[i].dts_us - start, p = s[i].dts_us + s[i].pts_us - start;
        s[i].dts_us = (int64_t)((double)d * 1e6 / timescale);
        s[i].pts_us = (int64_t)((double)p * 1e6 / timescale);
        if (s[i].pts_us > end_us)
            end_us = s[i].pts_us;
    }
    for (uint32_t e = 0; e < n_ss; e++) {
        const uint32_t k = mp4_u32(stss.p + 8 + 4 * (size_t)e);
        if (k >= 1 && k <= have)
            s[k - 1].key = 1;
    }
    t->s = s;
    t->n = have;
    t->duration_us = end_us + (int64_t)((double)last * 1e6 / timescale); // the last picture shown, for its time
    return 0;
}

static inline void mp4_close(mp4_file *f)
{
    free(f->video.s);
    free(f->audio.s);
    memset(f, 0, sizeof *f);
}

// 0 with at least one track whose samples can be read; -1 otherwise. f points into the file.
static inline int mp4_open(const uint8_t *file, size_t len, mp4_file *f)
{
    memset(f, 0, sizeof *f);
    const mp4_box moov = mp4_find((mp4_box){file, len}, "moov");
    size_t at = 0;
    char type[5];
    mp4_box trak;
    while (moov.p && mp4_next(moov, &at, type, &trak)) {
        if (memcmp(type, "trak", 4))
            continue;
        const mp4_box tkhd = mp4_find(trak, "tkhd"), mdia = mp4_find(trak, "mdia"), mdhd = mp4_find(mdia, "mdhd"),
                      hdlr = mp4_find(mdia, "hdlr"), stbl = mp4_find(mp4_find(mdia, "minf"), "stbl"),
                      stsd = mp4_find(stbl, "stsd"), elst = mp4_find(mp4_find(trak, "edts"), "elst");
        if (hdlr.n < 12 || mdhd.n < 24 || stsd.n < 16)
            continue;
        const int video = !memcmp(hdlr.p + 8, "vide", 4), audio = !memcmp(hdlr.p + 8, "soun", 4);
        mp4_track *t = video ? &f->video : &f->audio;
        if ((!video && !audio) || t->fourcc[0]) // the first of each kind
            continue;
        const uint32_t timescale = mdhd.p[0] == 1 ? mp4_u32(mdhd.p + 20) : mp4_u32(mdhd.p + 12);
        int64_t start = 0; // the first edit that shows media: where in the track playback begins
        for (uint32_t i = 0, n = elst.n >= 8 ? mp4_u32(elst.p + 4) : 0; i < n; i++) {
            const size_t es = elst.p[0] == 1 ? 20 : 12, o = 8 + es * (size_t)i;
            if (o + es > elst.n)
                break;
            const int64_t media = elst.p[0] == 1 ? (int64_t)mp4_u64(elst.p + o + 8) : (int32_t)mp4_u32(elst.p + o + 4);
            if (media >= 0) {
                start = media;
                break;
            }
        }
        size_t ea = 0;
        mp4_box entry;
        char fourcc[5];
        if (!mp4_next((mp4_box){stsd.p + 8, stsd.n - 8}, &ea, fourcc, &entry))
            continue;
        for (int i = 0; i < 4; i++)
            t->fourcc[i] = fourcc[i] >= 32 && fourcc[i] < 127 ? fourcc[i] : '?';
        if (video) {
            if (entry.n < 78)
                continue;
            f->width = mp4_u16(entry.p + 24);
            f->height = mp4_u16(entry.p + 26);
            const size_t m = tkhd.n && tkhd.p[0] == 1 ? 52 : 40;
            if (tkhd.n >= m + 36)
                f->orient = mp4_orient(tkhd.p + m);
            const mp4_box avcc = mp4_find((mp4_box){entry.p + 78, entry.n - 78}, "avcC");
            if (!memcmp(fourcc, "avc", 3) && avcc.n >= 7 && avcc.p[0] == 1) {
                f->avcc = avcc.p;
                f->avcc_len = avcc.n;
                f->nal_len = (avcc.p[4] & 3) + 1;
                t->supported = 1;
            }
        } else {
            if (entry.n < 28)
                continue;
            f->channels = mp4_u16(entry.p + 16);
            f->rate = mp4_u16(entry.p + 24);
            const unsigned version = mp4_u16(entry.p + 8); // QuickTime sound descriptions carry more
            const size_t skip = version == 1 ? 44 : version == 2 ? 64 : 28;
            if (!memcmp(fourcc, "mp4a", 4) && entry.n > skip) {
                const mp4_box in = {entry.p + skip, entry.n - skip};
                mp4_box esds = mp4_find(in, "esds");
                if (!esds.p)
                    esds = mp4_find(mp4_find(in, "wave"), "esds");
                if (esds.p)
                    mp4_esds(esds, f);
                t->supported = f->asc != NULL;
            }
        }
        if (mp4_samples(stbl, len, timescale, start, t) != 0)
            t->supported = 0;
    }
    if (f->video.n || f->audio.n)
        return 0;
    mp4_close(f);
    return -1;
}

// SPS and PPS from the avcC as Annex-B. Returns the bytes needed (out may be NULL to ask), 0 bad.
static inline size_t mp4_param_sets(const mp4_file *f, uint8_t *out, size_t cap)
{
    size_t n = 0, i = 6;
    for (int pass = 0; pass < 2; pass++) { // SPS list (5-bit count), then PPS (a byte)
        if (pass && i >= f->avcc_len)
            return 0;
        unsigned count = pass ? f->avcc[i++] : f->avcc[5] & 0x1fu;
        while (count--) {
            if (i + 2 > f->avcc_len)
                return 0;
            const size_t len = mp4_u16(f->avcc + i);
            i += 2;
            if (len > f->avcc_len - i)
                return 0;
            if (out && n + 4 + len <= cap) {
                static const uint8_t sc[4] = {0, 0, 0, 1};
                memcpy(out + n, sc, 4);
                memcpy(out + n + 4, f->avcc + i, len);
            }
            n += 4 + len;
            i += len;
        }
    }
    return n;
}

// Video sample i as one Annex-B access unit, parameter sets in front of a keyframe. Returns its
// length, 0 when malformed. *buf / *cap grow as needed.
static inline size_t mp4_access_unit(const mp4_file *f, const uint8_t *file, unsigned i, uint8_t **buf, size_t *cap)
{
    const mp4_sample *s = &f->video.s[i];
    const size_t ps = s->key ? mp4_param_sets(f, NULL, 0) : 0;
    const size_t want = ps + s->size + 4 * ((size_t)s->size / (f->nal_len + 1) + 1); // a start code may be longer than the prefix
    if (want > *cap) {
        uint8_t *b = realloc(*buf, want);
        if (!b)
            return 0;
        *buf = b;
        *cap = want;
    }
    size_t n = ps ? mp4_param_sets(f, *buf, *cap) : 0;
    const uint8_t *p = file + s->off;
    for (size_t at = 0; at + f->nal_len <= s->size;) {
        size_t len = 0;
        for (unsigned k = 0; k < f->nal_len; k++)
            len = len << 8 | p[at + k];
        at += f->nal_len;
        if (len > s->size - at)
            return 0;
        if (len) {
            static const uint8_t sc[4] = {0, 0, 0, 1};
            memcpy(*buf + n, sc, 4);
            memcpy(*buf + n + 4, p + at, len);
            n += 4 + len;
        }
        at += len;
    }
    return n;
}

// The last keyframe at or before t (decode order); 0 when none.
static inline unsigned mp4_key_before(const mp4_track *v, int64_t t_us)
{
    unsigned key = 0;
    for (unsigned i = 0; i < v->n && v->s[i].dts_us <= t_us; i++)
        if (v->s[i].key)
            key = i;
    return key;
}
