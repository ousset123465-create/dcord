// SPDX-License-Identifier: AGPL-3.0-or-later
// A Go Live whose capture stands still, or whose viewer loses the picture, through the real serve() and
// on_video() of src/stream.c on a simulated clock. The capture hands over 30 frames a second; a keyframe comes
// 40 ms after one is asked for, as the console's encoder does. Measured: how long a viewer waits for it, and for a
// packet they ask for again.
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "broadcast.h"
#include "voice.h"
#include "ws.h"
static long long sim_ms = 1000000;
static int sim_clock(clockid_t id, struct timespec *t)
{
    (void)id;
    t->tv_sec = (time_t)(sim_ms / 1000);
    t->tv_nsec = (long)(sim_ms % 1000) * 1000000;
    return 0;
}
static int sim_ws_recv(ws_conn *ws, int timeout_ms);
static int sim_ws_send(ws_conn *ws, int opcode, const void *data, size_t len)
{
    (void)ws, (void)opcode, (void)data, (void)len;
    return 0;
}
static int sim_wanted(void) { return 1; }
static int sim_key(void);
#define clock_gettime(id, t) sim_clock(id, t)
#define ws_recv sim_ws_recv
#define ws_send sim_ws_send
#define voice_wanted sim_wanted
#define bc_request_keyframe sim_key
#include "../src/stream.c"
#undef clock_gettime
#undef ws_recv
#undef ws_send
#undef voice_wanted
#undef bc_request_keyframe

int core_sign_out(void) { return -1; }
void core_quit(int forget_token) { (void)forget_token; }
void core_end_calls(void) {}
void app_alert(const char *context, const char *text, const char *icon, int urgent)
{
    (void)context, (void)text, (void)icon, (void)urgent;
}

static conn *c;
static int far_end;
static uint32_t rtcp_counter;
// The scene, in ms from its start.
static long long t0, frame_at, key_at, stop_from, stop_to, pli_at[4], nack_at, hold_at, end_at;
static long long asks[64], first_key_after, rtx_at, last_taken;
static int n_asks, n_frames;
static long long watch_from; // the first keyframe sent at or after this is the one waited for

// As capture_request_keyframe: less than 200 ms after the last one taken, a request is refused.
static int sim_key(void)
{
    if (last_taken && sim_ms - last_taken < 200)
        return 0;
    last_taken = sim_ms;
    if (n_asks < 64)
        asks[n_asks] = sim_ms - t0;
    n_asks++;
    if (!key_at)
        key_at = sim_ms + 40;
    return 1;
}

static void rtcp(const uint8_t *p, size_t n)
{
    uint8_t out[128];
    const size_t m = voice_gcm_seal_rtcp(c->key, rtcp_counter++, p, n, out, sizeof out);
    assert(m && send(far_end, out, m, 0) == (ssize_t)m);
}

// 1 ms of the world: the capture's frames, the viewer's reports, what the viewer gets.
static void world(void)
{
    const long long t = sim_ms - t0;
    if (t >= frame_at) {
        frame_at += 33;
        if (t < stop_from || t >= stop_to) {
            static uint8_t au[600] = {0, 0, 0, 1};
            const int key = key_at && sim_ms >= key_at;
            au[4] = key ? 0x65 : 0x41;
            memset(au + 5, 0x55, sizeof au - 5);
            const unsigned before = c->sent_frames;
            on_video(au, sizeof au, key);
            n_frames += c->sent_frames != before;
            if (key) {
                key_at = 0;
                if (!first_key_after && t >= watch_from && c->sent_frames != before)
                    first_key_after = t;
            }
        }
    }
    for (int i = 0; i < 4; i++)
        if (pli_at[i] && t == pli_at[i]) {
            const uint8_t pli[12] = {0x81, 206, 0, 2, 0, 0, 0, 1, 0, 0, 0, 77};
            rtcp(pli, sizeof pli);
        }
    if (nack_at && t == nack_at) {
        const uint16_t lost = (uint16_t)(c->seq_v - 1);
        const uint8_t nack[16] = {0x81, 205, 0, 3, 0, 0, 0, 1, 0, 0, 0, 77, (uint8_t)(lost >> 8), (uint8_t)lost, 0, 0};
        rtcp(nack, sizeof nack);
    }
    if (hold_at && t == hold_at) // a DAVE transition: viewers start from a keyframe
        c->need_idr = 1;
    uint8_t in[1500];
    ssize_t n;
    while ((n = recv(far_end, in, sizeof in, MSG_DONTWAIT)) > 0)
        if ((in[1] & 0x7f) == PT_H264_RTX && !rtx_at)
            rtx_at = t;
}

static int sim_ws_recv(ws_conn *ws, int timeout_ms)
{
    for (int i = 0; i < timeout_ms; i++) {
        sim_ms++;
        world();
    }
    if (sim_ms - t0 < end_at)
        return 0;
    ws->close_code = 1000;
    return WS_CLOSE;
}

static void scene(long long ms)
{
    int fds[2];
    c = calloc(1, sizeof *c);
    assert(c && socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
    int big = 4 << 20;
    setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    c->udp = fds[0];
    far_end = fds[1];
    c->video_ssrc = 77, c->audio_ssrc = 76, c->rtx_ssrc = 78;
    c->healthy = c->media_ok = 1;
    c->t0 = sim_ms;
    want = 1;
    c->gen = gen;
    media = c;
    t0 = sim_ms, end_at = ms;
    frame_at = key_at = first_key_after = rtx_at = n_asks = n_frames = 0;
    assert(serve(c) == 1000);
    media = NULL;
    close(fds[0]);
    close(fds[1]);
    free(c);
    stop_from = stop_to = nack_at = hold_at = watch_from = 0;
    memset(pli_at, 0, sizeof pli_at);
    sim_ms += 10000;
}

static int bad;
static void check(const char *what, long long got, long long most)
{
    const int ok = got >= 0 && got <= most;
    printf("%-4s %s: %lld (at most %lld)\n", ok ? "ok" : "FAIL", what, got, most);
    bad += !ok;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    // The periodic keyframe is asked for about 0, 3000, 6000, ... Each event sits right after one: the worst case.
    stop_from = 3200, stop_to = 4200;
    watch_from = 4200;
    scene(9000);
    check("capture stood still for 1 s: ms from the first frame back to a keyframe", first_key_after - 4200, 200);

    stop_from = 3200, stop_to = 3370; // the longest hitch in ovl21's capture.log: 168 ms
    scene(5900);
    check("a 170 ms hitch asks for no keyframe of its own: keyframes asked for in 5.9 s", n_asks, 2);

    pli_at[0] = 3300, pli_at[1] = 3500; // the first one's keyframe is out by 3400 and was lost too
    watch_from = 3500;
    scene(9000);
    check("a viewer's second PLI within 500 ms: ms to its keyframe", first_key_after - 3500, 450);

    pli_at[0] = 3100; // 100 ms after the periodic keyframe was asked for
    watch_from = 3100;
    scene(5900);
    // The capture takes it 200 ms after the periodic one; then 20 ms poll, 40 ms encoder, a 33 ms frame.
    check("a PLI right after the periodic keyframe is kept until the capture takes it: ms to its keyframe", first_key_after - 3100, 200);

    hold_at = 3300;
    watch_from = 3300;
    scene(9000);
    check("frames held back for a keyframe (DAVE transition): ms until one goes out", first_key_after - 3300, 150);

    nack_at = 3310;
    scene(5000);
    check("a lost packet asked for again: ms until it is sent", rtx_at ? rtx_at - 3310 : -1, 25);

    pli_at[0] = 1000, pli_at[1] = 1050, pli_at[2] = 1100, pli_at[3] = 1150;
    scene(2900);
    int close_together = 0;
    for (int i = 1; i < n_asks && i < 64; i++)
        close_together += asks[i] - asks[i - 1] < 480;
    check("a burst of PLIs: keyframes asked for less than 480 ms apart", close_together, 0);
    check("a burst of PLIs: keyframes asked for in 2.9 s", n_asks, 3);

    printf("stream resume: %d of 8 checks failed\n", bad);
    return bad != 0;
}
