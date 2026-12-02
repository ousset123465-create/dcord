// SPDX-License-Identifier: AGPL-3.0-or-later
// A watched Go Live through the real engine (voice_audio.c vau_stream_*): sealed RTP datagrams of a
// real H.264 clip in, as the stream's server would send them, and the decoded picture out of
// vau_video_latest_frame("0<streamer>"). Keyframe requests, sound, video_mode 0 and the app off the
// screen. Not covered here: Discord's server itself, and DAVE units (tests/dave_video.c has the
// same decrypt step). Host only, links the host FFmpeg.
#undef NDEBUG
#include <assert.h>
#include <opus.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "voice_audio.h"
#include "voice_proto.h"
#include "voice_video.h"

// The rest of the core, as tests/dave_video.c stubs it.
unsigned voice_call_id(void) { return 0; }
void voice_set_system_mute(int m) { (void)m; }
void notify_call_audio(void) {}
int overlay_reload(void) { return -1; }
const char *overlay_state(void) { return "off"; }
void log_printf(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    printf("  log: ");
    vprintf(fmt, a);
    puts("");
    va_end(a);
}

#define THEM "333333333333333333"
#define FEED "0" THEM
static uint8_t key[32];
static uint32_t counter = 1, ts = 1000;
static uint16_t seq = 10;

static void send_rtp(unsigned pt, uint32_t ssrc, uint16_t s, uint32_t t, int marker, int cvo, const uint8_t *p, size_t n)
{
    uint8_t plain[1500], out[1500];
    size_t h = 12;
    memset(plain, 0, 12);
    plain[0] = 0x80;
    plain[1] = (uint8_t)(pt | (marker ? 0x80 : 0));
    plain[2] = (uint8_t)(s >> 8), plain[3] = (uint8_t)s;
    plain[4] = (uint8_t)(t >> 24), plain[5] = (uint8_t)(t >> 16), plain[6] = (uint8_t)(t >> 8), plain[7] = (uint8_t)t;
    plain[8] = (uint8_t)(ssrc >> 24), plain[9] = (uint8_t)(ssrc >> 16), plain[10] = (uint8_t)(ssrc >> 8), plain[11] = (uint8_t)ssrc;
    if (cvo >= 0) {
        const uint8_t e[8] = {0xbe, 0xde, 0, 1, 0x40, (uint8_t)cvo, 0, 0};
        plain[0] |= 0x10;
        memcpy(plain + 12, e, 8);
        h += 8;
    }
    memcpy(plain + h, p, n);
    const size_t m = voice_gcm_seal(key, counter++, plain, h + n, out, sizeof out);
    assert(m);
    vau_stream_packet(out, m);
}

static int frame_cvo = -1;
static void emit(void *user, const uint8_t *p, size_t n, int marker)
{
    (void)user;
    send_rtp(101, 2001, seq++, ts, marker, marker ? frame_cvo : -1, p, n);
}

static int ends_unit(unsigned t, unsigned next) { return (t == 1 || t == 5) && next != 0; }

// The clip's access units (one slice each: x264 vectors), in order; returns how many were sent.
static unsigned send_clip(const uint8_t *b, size_t n)
{
    size_t pos = 0, len, start = 0;
    unsigned units = 0;
    const uint8_t *nal = h264_next_nal(b, n, &pos, &len);
    while (nal && len) {
        const unsigned t = nal[0] & 0x1f;
        size_t l2;
        const uint8_t *next = h264_next_nal(b, n, &pos, &l2);
        if (ends_unit(t, 1)) {
            const size_t end = (size_t)(nal - b) + len;
            h264_packetize(b + start, end - start, VOICE_VIDEO_MTU, emit, NULL);
            start = end;
            ts += 3000;
            units++;
            usleep(3000);
        }
        nal = next;
        len = l2;
    }
    return units;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    FILE *f = fopen(argc > 1 ? argv[1] : "tests/data/video-320x180-high.h264", "rb");
    assert(f);
    static uint8_t clip[4 << 20];
    const size_t n = fread(clip, 1, sizeof clip, f);
    fclose(f);
    for (int i = 0; i < 32; i++)
        key[i] = (uint8_t)(i * 7 + 1);
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
    voice_video_user them = {.audio_ssrc = 2000, .video_ssrc = 2001, .rtx_ssrc = 2002, .n_streams = 1};
    snprintf(them.user_id, sizeof them.user_id, "%s", THEM);
    them.streams[0].ssrc = 2001, them.streams[0].rtx_ssrc = 2002;
    vau_video_frame_info info;
    vau_video_counters c;

    vau_stream_attach(sv[0], key, 77, THEM);
    vau_stream_map(&them);
    assert(!vau_video_user_counters(THEM, &c) && vau_video_user_counters(FEED, &c)); // the camera id is untouched
    // The app has not said it is on screen: nothing is even queued.
    vau_stream_dave(0, NULL, NULL);
    unsigned units = send_clip(clip, n);
    usleep(100000);
    assert(units > 5 && vau_video_user_counters(FEED, &c) && c.packets == 0);
    printf("stream receive: app not on screen, %u units sent, 0 packets taken\n", units);

    vau_video_focus_beat(1);
    frame_cvo = 1; // and a phone's share, held upright
    units = send_clip(clip, n);
    usleep(200000);
    assert(vau_video_user_counters(FEED, &c));
    printf("stream receive: %u units sent, %u packets, %u frames, %u opened, %u decoded, %ux%u\n", units, c.packets, c.frames,
           c.decrypted, c.decoded, c.width, c.height);
    assert(c.frames >= units - 1 && c.decrypted == c.frames && c.decoded >= c.frames - 3 && c.width == 320 && c.height == 180);
    static uint8_t nv12[320 * 180 * 3 / 2];
    assert(vau_video_latest_frame(FEED, 0, nv12, sizeof nv12, &info) == 1 && info.width == 320);
    assert(((info.keyframe >> 1) & 7) == 1); // turn 90 clockwise reaches GET /api/video_frame
    assert(vau_video_latest_frame(THEM, 0, nv12, sizeof nv12, &info) == 0);

    // A loss asks the stream's server for a keyframe, sealed with the stream's key.
    uint8_t in[64], plain[64];
    while (recv(sv[1], in, sizeof in, MSG_DONTWAIT) > 0) {
    }
    usleep(1100000);
    seq += 5;
    const uint8_t junk[3] = {0x41, 1, 2};
    for (int i = 0; i < 3; i++)
        send_rtp(101, 2001, seq++, ts += 3000, 1, -1, junk, 3);
    ssize_t got = -1;
    for (int i = 0; i < 100 && got <= 0; i++) {
        usleep(10000);
        got = recv(sv[1], in, sizeof in, MSG_DONTWAIT);
    }
    assert(got > 0 && voice_gcm_open_rtcp(key, in, (size_t)got, plain, sizeof plain) == 12);
    assert(plain[1] == 206 && plain[7] == 77 && plain[10] == (2001 >> 8) && plain[11] == (2001 & 255)); // its own SSRC, not ours
    puts("stream receive: PLI for the server's own SSRC, sealed with the stream's key");

    // Its sound: 20 ms and 10 ms Opus.
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, NULL);
    static int16_t pcm[960 * 2];
    uint8_t opus[400];
    for (int i = 0; i < 4; i++) {
        const int m = opus_encode(enc, pcm, i < 2 ? 960 : 480, opus, sizeof opus);
        send_rtp(120, 2000, (uint16_t)(i + 1), (uint32_t)i * 960, 0, -1, opus, (size_t)m);
    }
    opus_encoder_destroy(enc);
    vau_stream_info si;
    vau_stream_get(&si);
    assert(si.audio == 3 && !strcmp(si.user, THEM) && si.dave_version == 0);

    // Off: the decoder closes within a tick or two, packets stop being taken.
    vau_video_focus_beat(0);
    usleep(100000);
    vau_video_user_counters(FEED, &c);
    const unsigned before = c.packets;
    assert(!c.decoding);
    send_clip(clip, n);
    usleep(100000);
    vau_video_user_counters(FEED, &c);
    assert(c.packets == before);
    vau_video_focus_beat(1);
    vau_video_set_mode(0);
    send_clip(clip, n);
    usleep(100000);
    vau_video_user_counters(FEED, &c);
    assert(c.packets == before);
    vau_video_set_mode(1);
    puts("stream receive: app unfocused and video_mode 0 both take nothing, decoder closed");

    // E2EE announced but no key yet: refused, never shown as if it were plain.
    vau_stream_dave(1, NULL, NULL);
    const unsigned decoded = c.decoded;
    send_clip(clip, n);
    usleep(150000);
    vau_video_user_counters(FEED, &c);
    assert(c.decrypt_failures > 0 && !strcmp(c.last_error, "no key") && c.decoded == decoded);
    vau_stream_detach();
    usleep(50000);
    assert(!vau_video_user_counters(FEED, &c) && vau_video_latest_frame(FEED, 0, nv12, sizeof nv12, &info) == 0);
    puts("stream receive: DAVE without a key refuses plain units; closing forgets everything. All passed");
    return 0;
}
