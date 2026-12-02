// SPDX-License-Identifier: AGPL-3.0-or-later
// Video receive, the pure part (docs/VIDEO-RECEIVE-PLAN.md, Phase 1): RTP header parse for
// any payload type, RFC 4588 RTX unwrap, a per-SSRC reorder buffer keyed by the 16-bit
// sequence number, and an RFC 6184 (packetization-mode 1) H.264 depacketizer that rebuilds
// each access unit as Annex-B with a 4-byte start code before every NAL, the layout libdave's
// H.264 frame decryptor expects. No sockets, threads or locks: voice_audio.c drives it from
// its video thread, tests/video_rtp.c checks it on the host.
//
// Build note: voice_audio.c compiles this module into itself (#include "video_rtp.c"), so the
// core needs no Makefile change. Do not also list src/video_rtp.c in APP_SRC/SELFTEST_SRC.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "video_orient.h"

#define VRTP_PT_H264 101      // what we offer in select protocol (src/stream.c PT_H264)
#define VRTP_PT_H264_RTX 102
#define VRTP_SLOTS 512        // reorder window in packets; a power of two
#define VRTP_MAX_PAYLOAD 1400 // larger RTP payloads are dropped (Discord uses ~1200)
#define VRTP_MAX_AU (4u << 20) // an access unit larger than this is dropped
#define VRTP_GAP_MS 80        // a missing packet is given up after this long
#define VRTP_PLI_MIN_MS 1000  // keyframe requests at most this often

// A parsed plain (already transport-decrypted) RTP packet.
typedef struct {
    uint8_t pt;
    int marker;
    uint16_t seq;
    uint32_t ts, ssrc;
    size_t off, len; // payload, after CSRCs, extension and before padding
    size_t ext, ext_len; // the one-byte-header extension elements (profile 0xBEDE), ext_len 0 none
    int8_t orient;       // video_orient.h from that extension, -1 when this packet says nothing
} vrtp_hdr;
// Any payload type. Returns 0, or -1 when malformed.
int vrtp_parse(const uint8_t *p, size_t n, vrtp_hdr *h);
// RFC 4588: the first two payload bytes of an RTX packet are the original sequence number.
// On success h->seq becomes that number and h->off/len skip it. Returns 0, or -1 if too short.
int vrtp_rtx_unwrap(const uint8_t *p, vrtp_hdr *h);

// One complete access unit, valid during the callback only.
typedef struct {
    const uint8_t *data; // Annex-B: 00 00 00 01 before every NAL
    size_t len;
    uint32_t ts;
    uint32_t ssrc;
    uint16_t first_seq, last_seq;
    int keyframe; // carries an IDR slice (NAL 5); SPS/PPS alone do not count
    unsigned nals;
    int orient; // the sender's newest orientation (video_orient.h), -1 never said
} vrtp_frame;
typedef void (*vrtp_frame_fn)(void *user, const vrtp_frame *f);

typedef struct {
    unsigned packets, duplicates, late, too_big, malformed;
    unsigned lost;          // sequence numbers given up on
    unsigned frames, keyframes;
    unsigned dropped_frames; // incomplete or waiting for a keyframe
    unsigned resets;        // a jump too far to reorder
    unsigned pli_requests;  // keyframe requests handed out
} vrtp_stats;

typedef struct {
    uint8_t used;
    uint8_t marker;
    uint16_t seq;
    uint16_t len;
    uint32_t ts;
    int8_t orient;
    int64_t at_ms;
    uint8_t payload[VRTP_MAX_PAYLOAD];
} vrtp_slot;

typedef struct {
    uint32_t ssrc;
    int started;          // the first packet set next_seq
    uint16_t next_seq;    // the oldest sequence number not yet handed to the depacketizer
    unsigned buffered;    // packets waiting in slots behind a gap
    int gap_next;         // packets were given up: the next unit to begin is broken too
    vrtp_slot *slots;     // VRTP_SLOTS, owned
    // depacketizer: the access unit being built
    uint8_t *au;
    size_t au_len, au_cap;
    int au_open;          // at least one packet of this AU was taken
    uint32_t au_ts;
    uint16_t au_first, au_last;
    int au_broken;        // a gap or a malformed packet inside it: never emitted
    int au_key;
    unsigned au_nals;
    int orient_said;      // the sender gave an orientation at least once
    unsigned orient;      // the newest one (video_orient.h)
    int in_fu;            // inside an FU-A (S seen, E not yet)
    int need_key;         // after a start or a loss: drop frames until a keyframe
    int want_pli;         // a keyframe request is due
    int64_t last_pli_ms;  // -1: never
    vrtp_frame_fn on_frame;
    void *user;
    vrtp_stats st;
} vrtp_rx;

// 0 on success, -1 out of memory. on_frame may be NULL (frames are counted only).
int vrtp_init(vrtp_rx *r, uint32_t ssrc, vrtp_frame_fn on_frame, void *user);
void vrtp_free(vrtp_rx *r);
// Forgets every buffered packet and the frame in progress; waits for a keyframe again.
void vrtp_reset(vrtp_rx *r);
// One media packet (header already parsed, RTX already unwrapped). now_ms: a monotonic clock.
void vrtp_push(vrtp_rx *r, const vrtp_hdr *h, const uint8_t *payload, int64_t now_ms);
// Gives up on missing packets older than VRTP_GAP_MS. Call it at least every few tens of ms.
void vrtp_poll(vrtp_rx *r, int64_t now_ms);
// 1 when a keyframe request (PLI) should go out now; records it. At most every VRTP_PLI_MIN_MS.
int vrtp_take_keyframe_request(vrtp_rx *r, int64_t now_ms);

// RTCP payload-specific feedback, plain (before transport encryption). Returns the length.
// PLI, RFC 4585 6.3.1: 12 bytes.
size_t vrtp_build_pli(uint8_t out[12], uint32_t sender_ssrc, uint32_t media_ssrc);
// FIR, RFC 5104 4.3.1: 20 bytes, with its command sequence number.
size_t vrtp_build_fir(uint8_t out[20], uint32_t sender_ssrc, uint32_t media_ssrc, uint8_t fir_seq);
