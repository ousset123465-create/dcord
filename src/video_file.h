// SPDX-License-Identifier: AGPL-3.0-or-later
// Videos posted in chats and DMs, played in the app with their sound. No route of its own:
//
//   1. The app plays the attachment as it plays a voice message: GET /api/voice_note/pcm?url=...
//      The core downloads the file (http.c, 16 MiB at most) and vn_decode hands an MP4 here
//      (vn_other_decode): the reply is the AAC track as mono 48 kHz PCM, or silence of the video's
//      length when it has none, so the app's player always has the clock.
//   2. While that plays, the app asks GET /api/video_frame for VFILE_USER, as it asks for a camera.
//      The first ask starts this clock; pictures are decoded ahead and shown when due, through the
//      same H.264 decoder, ring, downscale and turn as received video.
//
// Sound and picture are two players of one start: they begin within a frame request of each other
// (about 50 ms) and both run in real time. HYPOTHESIS: the drift over a clip is not audible; it was
// not measured on the console.
// No asks for VFILE_IDLE_MS (the app left the screen): the decoder closes, the clock goes on with
// the sound, and the picture rejoins at the keyframe before it.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define VFILE_USER "001"        // two zeros: neither a snowflake nor a Go Live id (stream_watch.h)
#define VFILE_MAX_SECONDS 600   // the sound reply is 96 KB a second
#define VFILE_IDLE_MS 1000
#define VFILE_BEHIND_US 500000  // this late: skip to the last keyframe before the clock

void vfile_init(void);

// ---- the clock (pure, tests/video_file.c) ----
enum { VFILE_NONE = 0, VFILE_READY, VFILE_PLAYING, VFILE_ENDED };
typedef struct {
    int state;
    int64_t start_ms, duration_ms, asked_ms;
} vfile_clock;

static inline void vfile_clock_load(vfile_clock *c, int64_t duration_ms)
{
    c->state = duration_ms > 0 ? VFILE_READY : VFILE_NONE;
    c->duration_ms = duration_ms;
    c->start_ms = c->asked_ms = -1;
}
// The app asked for a picture. 1 when this ask starts playback.
static inline int vfile_clock_ask(vfile_clock *c, int64_t now)
{
    c->asked_ms = now;
    if (c->state != VFILE_READY)
        return 0;
    c->state = VFILE_PLAYING;
    c->start_ms = now;
    return 1;
}
// The position in ms; -1 when not playing. Past the end: ended.
static inline int64_t vfile_clock_at(vfile_clock *c, int64_t now)
{
    if (c->state != VFILE_PLAYING)
        return -1;
    if (now - c->start_ms >= c->duration_ms) {
        c->state = VFILE_ENDED;
        return -1;
    }
    return now - c->start_ms;
}
static inline int vfile_clock_watched(const vfile_clock *c, int64_t now)
{
    return c->state == VFILE_PLAYING && now - c->asked_ms <= VFILE_IDLE_MS;
}

// Mono float at rate -> S16 at 48 kHz, 4-point Hermite. in: n samples; out: cap samples. Returns
// how many were written. Whole-clip, so there is no state to carry.
static inline size_t vfile_to_48k(const float *in, size_t n, unsigned rate, int16_t *out, size_t cap)
{
    size_t w = 0;
    if (!n || !rate)
        return 0;
    for (; w < cap; w++) {
        const uint64_t num = (uint64_t)w * rate;
        const size_t i = (size_t)(num / 48000);
        if (i >= n)
            break;
        const float t = (float)(num % 48000) / 48000.0f;
        const float a = in[i ? i - 1 : 0], b = in[i], c = in[i + 1 < n ? i + 1 : n - 1], d = in[i + 2 < n ? i + 2 : n - 1];
        const float c1 = 0.5f * (c - a), c2 = a - 2.5f * b + 2.0f * c - 0.5f * d, c3 = 0.5f * (d - a) + 1.5f * (b - c);
        float v = (((c3 * t + c2) * t + c1) * t + b) * 32767.0f;
        v = v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v;
        out[w] = (int16_t)(v < 0 ? v - 0.5f : v + 0.5f);
    }
    return w;
}
