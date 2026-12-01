// SPDX-License-Identifier: AGPL-3.0-or-later
// Debug dump of decrypted video (docs/INAPP-VIDEO-PLAYER-DESIGN.md, Phase 1): the first N
// plain access units of one SSRC, written as one raw Annex-B H.264 stream (<stem>.h264, 4-byte
// start codes, ready for `ffprobe -f h264`) plus a text index (<stem>.idx: frame, byte offset,
// length, keyframe, RTP timestamp). Off unless asked for (prefs video_dump, or the environment
// variable DCORD_VIDEO_DUMP on the host).
//
// The caller (the video thread) never touches the file system: vdump_add copies the unit into
// a queue that one writer thread drains. A full queue ends the dump instead of waiting, and
// the dump stops at max_frames or max_bytes, whichever comes first.
//
// Build note: voice_audio.c compiles this module into itself (#include "video_dump.c"), like
// video_rtp.c, so the core needs no Makefile change.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define VDUMP_DEFAULT_FRAMES 30
#define VDUMP_MAX_FRAMES 600
#define VDUMP_MAX_BYTES (32u << 20)   // written in total by one dump
#define VDUMP_QUEUE_BYTES (8u << 20)  // waiting for the writer; more ends the dump

typedef struct {
    char h264[256], idx[256];
    unsigned max_frames, frames;
    size_t max_bytes, bytes;
    uint32_t ssrc;
    int active;    // frames are being taken
    int done;      // finished (cap reached, queue full or ended): no new dump in this call
    const char *why; // why it ended
} vdump;

// The frame count asked for: a setting of 0 is off, 1 means VDUMP_DEFAULT_FRAMES, 2 and up
// that many frames (at most VDUMP_MAX_FRAMES).
unsigned vdump_frames_wanted(int setting);
// Starts a dump into dir (created if missing, one level) as <dir>/<stem>.h264 and .idx.
// 0 on success, -1 if the directory cannot be made or the paths do not fit.
int vdump_begin(vdump *d, const char *dir, const char *stem, uint32_t ssrc, unsigned max_frames, size_t max_bytes);
// One plain Annex-B access unit. 1 queued; 0 not taken (inactive, or the dump just ended).
int vdump_add(vdump *d, const uint8_t *au, size_t n, int keyframe, uint32_t rtp_ts);
// Ends the dump (a new call, or the caller is done). Queued writes still complete.
void vdump_end(vdump *d, const char *why);
// Waits up to timeout_ms for the writer to finish every queued write. 1 when idle.
int vdump_wait_idle(int timeout_ms);
// Totals since the start: writes that failed, and units refused for a full queue.
void vdump_totals(unsigned *write_errors, unsigned *queue_full);

// ---- decoded frames (docs/INAPP-VIDEO-PLAYER-DESIGN.md, Phase 2a) -------------------------
// prefs video_dump 3 (with video_decode on), or DCORD_VIDEO_DECODE_TEST on the host: the first
// N decoded pictures of one SSRC as <stem>.y4m (YUV4MPEG2, I420, plays in ffplay/mpv/VLC) and
// the luma of the first VDUMP_PGM_FRAMES of them as <stem>-<n>.pgm (binary P5, opens in any
// image viewer). Same writer thread and queue as the Annex-B dump; never waits.
#define VDUMP_DECODED_SETTING 3
#define VDUMP_PGM_FRAMES 3
#define VDUMP_DECODED_MAX_BYTES (64u << 20)
typedef struct {
    char y4m[256], pgm_stem[240];
    unsigned width, height, max_frames, frames;
    size_t max_bytes, bytes;
    uint32_t ssrc;
    int active, done;
    const char *why;
} vdump_dec;
// Starts <dir>/<stem>.y4m for pictures of width x height. 0, or -1 (directory, path, queue).
int vdump_dec_begin(vdump_dec *d, const char *dir, const char *stem, uint32_t ssrc, unsigned width, unsigned height,
                    unsigned max_frames, size_t max_bytes);
// One NV12 picture (video_decode.h layout). 1 queued; 0 not taken (inactive, size changed,
// limits, queue full: the dump ends).
int vdump_dec_add(vdump_dec *d, const uint8_t *nv12, unsigned width, unsigned height);
void vdump_dec_end(vdump_dec *d, const char *why);
