// SPDX-License-Identifier: AGPL-3.0-or-later
// Which way up a received picture is (pure, header-only C, no allocation). A phone held upright
// encodes its sensor's landscape picture and says "turn me": the decoder does not act on it, so
// the picture came out lying on its side. One byte carries it through the core:
//
//   bits 0-1  quarter turns CLOCKWISE that make the decoded picture upright (0..3)
//   bit 2     mirror left-right first, then turn
//
// Sources, strongest first:
//   1. RTP header extension urn:3gpp:video-orientation (CVO, 3GPP TS 26.114 7.4.5), one byte
//      0000 C F R1 R0: what WebRTC senders use when it is negotiated; R is the clockwise turn the
//      receiver applies (libwebrtc ConvertCVOByteToVideoRotation). Sticky: libwebrtc sends it on
//      keyframes, on changes and on every turned frame. F is not acted on (libwebrtc ignores it).
//      HYPOTHESIS: Discord numbers it 4 (the WebRTC list); 13 is Chrome's. The core logs the ids
//      and bytes it sees ("video rx: ssrc N header extensions"), which settles it.
//   2. H.264 SEI display orientation (payload type 47, Annex D.2.26).
//   3. An MP4's track matrix (video_mp4.h), for posted videos.
// With none of these nothing is turned: a portrait picture (height > width) is upright already,
// and a landscape picture without a flag is a landscape.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define VORIENT_TURNS 3u
#define VORIENT_MIRROR 4u
#define VORIENT_MASK 7u
#define VORIENT_CVO_ID 4
#define VORIENT_CVO_ID_CHROME 13

static inline unsigned vorient_make(int turns_cw, int mirror)
{
    return (unsigned)(((turns_cw % 4) + 4) % 4) | (mirror ? VORIENT_MIRROR : 0);
}
static inline int vorient_degrees(unsigned o) { return (int)(o & VORIENT_TURNS) * 90; }
static inline int vorient_swaps(unsigned o) { return (o & 1) != 0; } // 90 or 270: width and height trade places

static inline void vorient_size(unsigned o, unsigned w, unsigned h, unsigned *uw, unsigned *uh)
{
    *uw = vorient_swaps(o) ? h : w;
    *uh = vorient_swaps(o) ? w : h;
}

// Where the decoded pixel (x, y) of a w x h plane lands in the upright plane.
static inline void vorient_map(unsigned o, unsigned w, unsigned h, unsigned x, unsigned y, unsigned *ux, unsigned *uy)
{
    if (o & VORIENT_MIRROR)
        x = w - 1 - x;
    switch (o & VORIENT_TURNS) {
    case 0: *ux = x, *uy = y; break;
    case 1: *ux = h - 1 - y, *uy = x; break;
    case 2: *ux = w - 1 - x, *uy = h - 1 - y; break;
    default: *ux = y, *uy = w - 1 - x; break;
    }
}

// The CVO byte; -1 when it cannot be one (the upper four bits must be zero).
static inline int vorient_from_cvo(uint8_t b) { return (b & 0xf0) ? -1 : (int)vorient_make(b & 3, 0); }

// Walks a one-byte-header extension block (RFC 8285 profile 0xBEDE), n bytes of elements. Returns
// the orientation, or -1. list (cap bytes, may be NULL): "id(len)=firstbyte ..." for the log.
static inline int vorient_from_rtp_ext(const uint8_t *e, size_t n, char *list, size_t cap)
{
    int found = -1, chrome = -1;
    size_t at = 0;
    if (list && cap)
        list[0] = 0;
    for (size_t i = 0; i < n;) {
        const unsigned id = e[i] >> 4, len = (e[i] & 15u) + 1;
        if (e[i] == 0) { // padding
            i++;
            continue;
        }
        if (id == 15 || i + 1 + len > n)
            break;
        if (len == 1 && id == VORIENT_CVO_ID)
            found = vorient_from_cvo(e[i + 1]);
        else if (len == 1 && id == VORIENT_CVO_ID_CHROME)
            chrome = vorient_from_cvo(e[i + 1]);
        if (list && at + 16 < cap)
            at += (size_t)snprintf(list + at, cap - at, "%s%u(%u)=%02x", at ? " " : "", id, len, e[i + 1]);
        i += 1 + len;
    }
    return found >= 0 ? found : chrome;
}

// The display orientation SEI in an Annex-B unit: the orientation, or -1 (none, or cancelled).
static inline int vorient_from_sei(const uint8_t *au, size_t n)
{
    for (size_t i = 0; i + 4 < n; i++) {
        if (au[i] || au[i + 1] || au[i + 2] != 1)
            continue;
        const unsigned type = au[i + 3] & 0x1f;
        if (type == 1 || type == 5)
            return -1; // SEI comes before the slices
        if (type != 6)
            continue;
        uint8_t r[256]; // the RBSP's start: orientation is a few bytes
        size_t m = 0, zeros = 0;
        for (size_t k = i + 4; k < n && m < sizeof r; k++) {
            if (zeros >= 2 && au[k] <= 1) // the next start code, or trailing zeros
                break;
            if (zeros >= 2 && au[k] == 3) {
                zeros = 0;
                continue;
            }
            zeros = au[k] ? 0 : zeros + 1;
            r[m++] = au[k];
        }
        for (size_t p = 0; p + 2 < m;) {
            unsigned pt = 0, size = 0;
            while (p < m && r[p] == 0xff)
                pt += 255, p++;
            if (p >= m)
                break;
            pt += r[p++];
            while (p < m && r[p] == 0xff)
                size += 255, p++;
            if (p >= m)
                break;
            size += r[p++];
            if (pt == 47 && size >= 3 && p + 3 <= m) {
                // cancel u(1), hor_flip u(1), ver_flip u(1), anticlockwise_rotation u(16), ...
                if (r[p] & 0x80)
                    return -1;
                const int hflip = (r[p] >> 6) & 1, vflip = (r[p] >> 5) & 1;
                const unsigned acw = ((unsigned)(r[p] & 0x1f) << 11) | ((unsigned)r[p + 1] << 3) | (r[p + 2] >> 5);
                const int quarter = (int)((acw + 8192) / 16384) % 4; // 65536 is a full turn
                // Up-down is left-right plus half a turn.
                return (int)vorient_make(-quarter + (vflip ? 2 : 0), hflip ^ vflip);
            }
            p += size;
        }
    }
    return -1;
}
