// SPDX-License-Identifier: AGPL-3.0-or-later
// Video receive in the voice engine (docs/VIDEO-RECEIVE-PLAN.md Phases 0-1). Implemented in
// voice_audio.c, which shares the call's UDP socket, transport key and RTP nonce counter:
// rx() moves video datagrams (PT 101/102 or an SSRC op 12 announced) into a queue, and a
// separate video thread opens, reorders and depacketizes them (video_rtp.h) and asks for
// keyframes with a sealed RTCP PLI. Audio never waits on video: the video thread never takes
// the engine mutex while it holds the queue's, and the audio budget of 64 datagrams a tick
// is counted for audio only.
//
// DAVE (docs/INAPP-VIDEO-PLAYER-DESIGN.md, Phase 1): each reassembled Annex-B unit is
// decrypted with the sender's own decryptor, the one their audio uses (one key ratchet and one
// nonce counter per sender cover audio and video). Units before the first decrypted keyframe
// are dropped; the rest go to the sink: the debug dump (video_dump.h) and, with prefs
// video_decode on (Phase 2a, default off), the H.264 decoder (video_decode.h), whose NV12
// pictures land in a latest-wins ring per decoded user (vau_video_latest_frame).
#pragma once
#include <stddef.h>
#include <stdint.h>

#include <dave/dave.h>

#include "video_decode.h"
#include "voice_proto.h"

// The connection negotiated video receive (prefs video_receive). Call after vau_attach;
// vau_attach and vau_detach turn it off and forget every mapping.
void vau_video_enable(int on);
// Op 12: the user's video, RTX and simulcast SSRCs (replaces their previous ones).
void vau_video_map(const voice_video_user *u);
void vau_video_forget(const char *user_id);
// Complete H.264 access units reassembled for this user so far in the call (all their SSRCs).
// Returns 1 when the user has any mapped SSRC.
int vau_video_user_stats(const char *user_id, unsigned *frames, unsigned *keyframes);
// ---- a watched Go Live (src/stream.c, stream_watch.h) ----------------------------------------
// It has its own voice server: its own socket, transport key, nonce counter, SSRCs and DAVE group.
// stream.c runs that connection; its packets come here and take the cameras' path (video_rtp, DAVE,
// the decoder, a ring, GET /api/video_frame) as the user "0<streamer>" (sw_screen_user), so a camera
// and a Go Live of one person are two pictures. SSRCs of the two servers may be equal: inside, the
// stream's have their top bit flipped. Its sound (Opus) is mixed into the call.
// fd: the connected UDP socket, stream.c's to close after vau_stream_detach.
void vau_stream_attach(int fd, const uint8_t key[32], uint32_t self_ssrc, const char *streamer);
void vau_stream_detach(void);
// The stream's DAVE state: version 0 is a plain stream, opened as it is; otherwise the streamer's
// current ratchet, one handle for video and one for audio (NULL: no key yet). The caller destroys them.
void vau_stream_dave(int version, DAVEKeyRatchetHandle video, DAVEKeyRatchetHandle audio);
// Op 12 on the stream's voice server.
void vau_stream_map(const voice_video_user *u);
// One datagram from the stream's server. Dropped while video is off (video_mode, app focus).
void vau_stream_packet(const uint8_t *pkt, size_t n);
// Called with the streamer's id for every full-view frame request of a "0<streamer>" id.
void vau_stream_on_view(void (*fn)(const char *streamer));
// What GET /api/voice says about it (voice.c): whose, the state, the last error, DAVE version (-1 unknown).
typedef struct {
    char user[24], state[12], error[96];
    int dave_version;
    unsigned packets, audio;
} vau_stream_info;
void vau_stream_note(const char *user, const char *state, const char *error);
void vau_stream_get(vau_stream_info *out);

// A posted video being played (src/video_file.c): frames for its user ids come from there.
typedef struct {
    // As vau_video_latest_frame; -2 when the id is not the player's.
    int (*latest)(const char *user_id, uint64_t after_seq, uint8_t *nv12, size_t cap, vdec_ring_info *info);
    int (*decoding)(const char *user_id); // 1 while it has or will have frames
} vau_video_source;
void vau_video_set_source(const vau_video_source *s); // a static object, or NULL

// Seals a plain RTCP packet with the call's key and shared counter and sends it. 0 on success.
int vau_video_send_rtcp(const uint8_t *plain, size_t len);

// ---- per-user counters (GET /api/voice video[]) ----------------------------------------
#define VAU_VIDEO_ERR 48
typedef struct {
    unsigned packets;             // RTP packets that reached the reorder buffer (media and RTX)
    unsigned frames, keyframes;   // access units reassembled, and how many carried an IDR
    unsigned decrypted;           // units DAVE opened (or plain units of a non-E2EE call)
    unsigned keyframes_decrypted;
    unsigned decrypt_failures;    // refused by DAVE, or no peer / no key to try
    unsigned invalid_nonce;       // failures with DAVE_DECRYPTOR_RESULT_CODE_INVALID_NONCE
    unsigned dropped_before_key;  // decrypted, but no decrypted keyframe yet: not delivered
    char last_error[VAU_VIDEO_ERR];
    // Phase 2a decode (prefs video_decode); all 0 while it is off
    int decoding;                 // a decoder is open for this user now
    unsigned decoded;             // pictures out of the decoder
    unsigned keyframes_decoded;   // of them IDR pictures
    unsigned decode_errors;       // refused units, concealed pictures, unsupported streams
    unsigned decode_dropped_before_key; // delivered, but the decoder waited for a keyframe
    unsigned dropped_overload;    // delivered, not decoded: no decoder slot, backlog, ring full
    unsigned decode_us_last, decode_us_avg, decode_us_max; // one decode call, microseconds
    unsigned width, height;       // the last picture
    char decode_error[VAU_VIDEO_ERR];
} vau_video_counters;
// Sums the user's SSRCs; last_error is the newest. Returns 1 when the user has any mapped SSRC.
int vau_video_user_counters(const char *user_id, vau_video_counters *c);

// ---- decoded pictures (Phase 2a, prefs video_decode) -------------------------------------
// NV12 (video_decode.h vdec_nv12_size: Y w*h, then interleaved CbCr ceil(h/2) rows of
// 2*ceil(w/2) bytes). pts in the info is the RTP timestamp (90 kHz); seq counts pictures of
// that decoder from 1; at_ms is the core's monotonic clock at decode.
// info->keyframe is VFRAME_PIC (video_frame.h): bit 0 an IDR, bits 1-3 the orientation to apply.
typedef vdec_ring_info vau_video_frame_info;
// The newest picture of the user's decoder if its seq > after_seq: 1 copied into nv12 (cap
// bytes); 0 nothing newer or no decoder for the user; -1 cap too small or nv12 NULL (info
// filled: info->size is what to allocate). Any thread; copies outside the engine's locks.
int vau_video_latest_frame(const char *user_id, uint64_t after_seq, uint8_t *nv12, size_t cap,
                           vau_video_frame_info *info);

// ---- forwarded units for the app's hardware decoder (prefs video_hwdec, src/video_au.h) ----------
// GET /api/video_au: subscribes user_id (the one user whose decrypted units the video thread copies
// from now on), then copies the framed records with seq > after into dst (whole records, at most cap
// bytes), waiting up to wait_ms for the first. need_key: ask the sender for a keyframe. Returns the
// bytes, *records the count. The synthetic user VFWD_SYNTH_USER (prefs video_hwdec_synth) is served
// from a file by a thread of its own. Any thread; never takes the engine's locks.
size_t vau_video_au_read(const char *user_id, uint64_t after, int wait_ms, int need_key, uint8_t *dst, size_t cap,
                         unsigned *records);

// ---- video_mode, the quality ladder and the app's views (video_policy.h) -------------------
// The mode the video path obeys (prefs video_mode, refreshed by the voice thread): Off makes
// rx() drop video datagrams and the video thread close every decoder at once.
void vau_video_set_mode(int mode);
// The mode in effect: VMODE_OFF also while the app is not on screen (vfocus below).
int vau_video_mode(void);
// The app's focus heartbeat (POST /api/video_focus, and every GET /api/video_frame as focused).
// No focused beat for VFOCUS_TIMEOUT_MS, or a beat saying not focused: every decoder closes and
// rx drops video until the next focused beat. Audio is not affected.
void vau_video_focus_beat(int focused);
// Whose cameras may be taken and decoded (video_live.h), "id,id" from the same POST; NULL: no list, the first
// VLIVE_BUDGET that come. Who left the list loses the decoder and its memory within one pass of the video
// thread, who joined is asked for a keyframe, and op 15 follows (vau_video_quality_gen).
void vau_video_set_live(const char *list);
// 1 when a list is known and user is on it, 0 known and not on it, -1 no list.
int vau_video_live(const char *user_id);
// How many cameras are on in the call (the voice thread, every op 15 check): from VCROWD_CAMERAS
// (video_policy.h) every camera but the watched one is held at T0, the lowest simulcast layer.
void vau_video_set_cameras(int n);
// The app's view of a user, from GET /api/video_frame: role VROLE_THUMB, _FULL or _WATCH, and the
// app's cumulative frames shown and frames dropped as stale for that user. Any thread.
void vau_video_note_view(const char *user_id, int role, unsigned consumed, unsigned stale);
typedef struct {
    int tier;               // the current tier (video_policy.h vq_tier_table)
    unsigned changes;       // tier changes since the decoder opened
    int role;               // VROLE_THUMB, VROLE_FULL or VROLE_WATCH (who is looking now)
    int single_layer;       // the sender maps one SSRC: tiers scale the transport only
    unsigned max_w, max_h;  // what GET /api/video_frame sends at this tier
    unsigned interval_ms;   // and how often
} vau_video_quality;
// 1 when the user has a decoder and so a ladder; else 0 (q untouched).
int vau_video_get_quality(const char *user_id, vau_video_quality *q);
// Grows whenever a tier, a role or a decoder changes: the voice thread then re-sends op 15.
unsigned vau_video_quality_gen(void);

// ---- the decrypt step, pure (tests/dave_video.c) ---------------------------------------
// Per-SSRC state, owned by the video thread.
typedef struct {
    unsigned frames, decrypted, keyframes, failed, invalid_nonce, before_key, delivered;
    int have_key;            // a keyframe decrypted since the start or the last failure
    int last_rc;             // the last DAVE result code that failed, 0 none
    const char *last_error;  // a static string, NULL none
} vau_video_rx;

enum { VAU_VIDEO_DROP = 0, VAU_VIDEO_DELIVER = 1 };
// One reassembled unit (Annex-B, 4-byte start codes, vrtp_frame). dec: the sender's decryptor,
// or NULL when the call is not E2EE (the unit is plain already). *buf/*cap: a growable buffer
// the caller owns. VAU_VIDEO_DELIVER: *out/*out_len is the plain unit, valid until the next
// call. Never in passthrough: an unencrypted unit given with a decryptor is refused.
int vau_video_open_unit(vau_video_rx *st, DAVEDecryptorHandle dec, const uint8_t *au, size_t n, int keyframe,
                        uint8_t **buf, size_t *cap, const uint8_t **out, size_t *out_len);
// A unit that could not be tried (no peer, no key): counted as a failure; the next unit must
// be a keyframe again.
void vau_video_rx_fail(vau_video_rx *st, const char *why);
// The first SPS in an Annex-B unit (clear under DAVE): profile_idc, constraint flags, level_idc.
// Returns 0, or -1 when the unit has no SPS.
int vau_h264_sps_info(const uint8_t *au, size_t n, unsigned *profile, unsigned *constraints, unsigned *level);
