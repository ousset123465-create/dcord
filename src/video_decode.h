// SPDX-License-Identifier: AGPL-3.0-or-later
// H.264 decode of received video (docs/INAPP-VIDEO-PLAYER-DESIGN.md, Phase 2a): one decoder per
// stream around FFmpeg's avcodec, fed whole decrypted Annex-B access units (the depacketizer's
// units after DAVE, voice_audio.c video_sink), giving NV12 frames.
//
//   - Bounded: at most VDEC_MAX_DECODERS decoders exist at once; vdec_open refuses more and the
//     caller drops that stream. The codec context is created lazily, on the first keyframe
//     that carries an SPS and a PPS (they also go in as extradata), so a stream that never
//     shows a keyframe costs a few bytes.
//   - First-IDR gate: units before the first decodable keyframe, and after an error or a
//     vdec_resync, are dropped (counted) until the next keyframe; the caller should ask the
//     sender for one (RTCP PLI). A keyframe here is a unit with an IDR slice (NAL 5).
//   - Never blocks beyond the decode call: no locks, no waiting; vdec_decode is
//     avcodec_send_packet plus avcodec_receive_frame (timed: last/avg/max), and vdec_output
//     the NV12 copy into the caller's buffer (a ring slot, see below).
//
// Without FFmpeg (HAVE_FFMPEG undefined: the host core and its tests) every decoder call fails
// cleanly (vdec_available() is 0) and the pure parts (SPS parse, NV12 layout, frame ring) work.
// Not thread-safe per decoder: one thread owns a vdec (the core's video thread).
#pragma once
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "video_live.h"

#define VDEC_CAMERAS VLIVE_BUDGET // of them for the call's cameras (video_live.h: the one number to raise)
#define VDEC_SLOTS (VDEC_CAMERAS + 1) // picture rings in the engine: the cameras, and one watched Go Live
#define VDEC_MAX_DECODERS (VDEC_SLOTS + 1) // concurrent decoders (process-wide): the rings, and one posted video (video_file.c)
#define VDEC_MAX_W 1920        // larger pictures are refused (memory bound)
#define VDEC_MAX_H 1088
#define VDEC_SIZE_OK(w, h) (((w) >= (h) ? (w) : (h)) <= VDEC_MAX_W && ((w) >= (h) ? (h) : (w)) <= VDEC_MAX_H) // portrait too
#define VDEC_MAX_THREADS 4

// 1 when the build has the FFmpeg H.264 decoder.
int vdec_available(void);

// ---- SPS (pure) --------------------------------------------------------------------------
typedef struct {
    unsigned profile, constraints, level;
    unsigned chroma_format_idc, bit_depth_luma, bit_depth_chroma;
    unsigned width, height; // after frame cropping
} vdec_sps;
// Parses the first SPS (NAL 7) in an Annex-B unit, emulation prevention removed. 0 or -1.
int vdec_sps_parse(const uint8_t *au, size_t n, vdec_sps *out);
// Bit mask of the NAL unit types present in an Annex-B unit (bit t for type t, 0..31).
uint32_t vdec_nal_types(const uint8_t *au, size_t n);

// ---- NV12 layout (pure) ------------------------------------------------------------------
// Y plane width x height (stride width), then interleaved CbCr: ceil(h/2) rows of
// 2 * ceil(w/2) bytes. Size in bytes of one frame; 0 for a bad size.
size_t vdec_nv12_size(unsigned width, unsigned height);

// ---- the decoder -------------------------------------------------------------------------
typedef struct {
    unsigned units;              // units given to vdec_decode
    unsigned decoded;            // frames output (NV12 written)
    unsigned keyframes_decoded;  // of them, IDR pictures
    unsigned errors;             // packets refused, frames flagged corrupt, unsupported formats
    unsigned dropped_before_key; // units dropped waiting for a keyframe (start, error, resync)
    unsigned last_us;            // the last decode call (send + receive), microseconds
    uint64_t total_us;           // summed over every call that was given to avcodec
    unsigned timed;              // calls in total_us
    unsigned max_us;
    unsigned width, height;      // the last frame, 0 before one
    char last_error[48];
} vdec_stats;

typedef struct vdec vdec;

// A decoder slot. threads: 1 = single-threaded, 2..VDEC_MAX_THREADS frame threads. NULL when
// VDEC_MAX_DECODERS are open, there is no FFmpeg, or no memory.
vdec *vdec_open(int threads);
void vdec_close(vdec *d);
// Decoders open now (process-wide).
int vdec_open_count(void);

enum {
    VDEC_ERROR = -1,     // refused by the decoder (counted); keyframe needed again
    VDEC_NONE = 0,       // taken, no picture out yet
    VDEC_FRAME = 1,      // a picture is held: *pic describes it, vdec_output copies it out
    VDEC_DROPPED = 2,    // dropped: waiting for a keyframe (counted in dropped_before_key)
};
typedef struct {
    unsigned width, height;
    size_t size;      // vdec_nv12_size(width, height)
    int keyframe;     // an IDR picture
    int64_t pts;      // the pts given with the unit that produced it
} vdec_picture;

// One access unit (Annex-B, any start-code length). pts is carried to the picture. On
// VDEC_FRAME the newest picture of this call is held until the next vdec_decode/vdec_flush.
int vdec_decode(vdec *d, const uint8_t *au, size_t n, int64_t pts, vdec_picture *pic);
// Writes the held picture as NV12 (pic->size bytes). 0, or -1 when cap is too small or no
// picture is held.
int vdec_output(vdec *d, uint8_t *nv12, size_t cap);
// End of stream (tests): holds one delayed picture per call. VDEC_FRAME or VDEC_NONE.
int vdec_flush(vdec *d, vdec_picture *pic);
// Forget the reference chain (overload, a gap the caller knows of): drop until a keyframe.
void vdec_resync(vdec *d, const char *why);
// 1 when the decoder waits for a keyframe.
int vdec_waiting_key(const vdec *d);
void vdec_get_stats(const vdec *d, vdec_stats *s);

// ---- AAC, whole clips (src/video_file.c) ---------------------------------------------------
// Decodes the packets next gives (1 with *p and *n, 0 at the end) with this AudioSpecificConfig into
// mono float samples (the mean of the channels) at *rate. *out is malloc'd. Stops at max_seconds.
// 0, or -1 when nothing decoded (or there is no FFmpeg).
typedef int (*vdec_packet_fn)(void *user, const uint8_t **p, size_t *n);
int vdec_aac_decode(const uint8_t *asc, size_t asc_len, vdec_packet_fn next, void *user, unsigned max_seconds,
                    float **out, size_t *samples, unsigned *rate);

// ---- latest-wins frame ring (pure) ---------------------------------------------------------
// One producer (the video thread) and any readers. The producer takes a slot that is neither
// the newest nor being read, writes it outside the lock and publishes it; readers copy the
// newest under a read mark, also outside the lock. With VDEC_RING_SLOTS = 3 there is always a
// slot unless two readers hold two different slots; then the frame is dropped (counted).
#define VDEC_RING_SLOTS 3
typedef struct {
    uint8_t *buf;
    size_t cap, size;
    unsigned width, height;
    int keyframe;
    int64_t pts;
    uint64_t seq;
    int64_t at_ms;
    int readers;
} vdec_ring_slot;
typedef struct {
    pthread_mutex_t mu;
    vdec_ring_slot s[VDEC_RING_SLOTS];
    int newest;          // index, -1 none
    int writing;         // index taken by the producer, -1 none
    uint64_t seq;        // frames published
    unsigned dropped;    // no free slot, or no memory
    uint32_t tag;        // the owner (the core: the stream's SSRC), set by vdec_ring_reset
} vdec_ring;
typedef struct {
    unsigned width, height;
    size_t size;
    int keyframe;
    int64_t pts;
    uint64_t seq;   // 1, 2, ... in publish order
    int64_t at_ms;  // the caller's clock at publish
} vdec_ring_info;

void vdec_ring_init(vdec_ring *r);
void vdec_ring_free(vdec_ring *r);   // no reader or producer may be active
// Forgets the frames (keeps the buffers) and names the new owner; 0 = unowned.
void vdec_ring_reset(vdec_ring *r, uint32_t tag);
// Producer: a buffer of at least size bytes to write the next frame into; NULL when no slot
// is free or there is no memory (counted in dropped). Publish or abandon it next.
uint8_t *vdec_ring_begin(vdec_ring *r, size_t size);
void vdec_ring_publish(vdec_ring *r, const vdec_picture *pic, int64_t at_ms);
void vdec_ring_abandon(vdec_ring *r);
// Reader: copies the newest frame if the ring belongs to tag (0: any owner) and its seq >
// after_seq. 1 copied; 0 nothing newer (or another owner); -1 cap too small or dst NULL (info
// filled, nothing copied: a way to ask for the size).
int vdec_ring_read(vdec_ring *r, uint32_t tag, uint64_t after_seq, uint8_t *dst, size_t cap, vdec_ring_info *info);
