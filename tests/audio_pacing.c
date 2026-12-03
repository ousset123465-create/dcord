// SPDX-License-Identifier: AGPL-3.0-or-later
// The call's sound on its way to a USB headset, through the real engine (src/voice_audio.c) on a simulated
// clock: sealed Opus arrives from the network with jitter, loss and reordering, the engine ticks every
// 20 ms, the headset's pump takes 8 ms blocks at its own clock. While someone talks, no block may come
// out short. Every buffer is measured against the period it has to bridge, by what the headset gets.
#undef NDEBUG
#include <assert.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static long long sim_us = 1000000000;
static int sim_clock(clockid_t id, struct timespec *t)
{
    (void)id;
    t->tv_sec = (time_t)(sim_us / 1000000);
    t->tv_nsec = (long)(sim_us % 1000000) * 1000;
    return 0;
}
#define clock_gettime(id, t) sim_clock(id, t)
#include "../src/voice_audio.c"
#undef clock_gettime

enum { PULL = 384, MAX_PKTS = 40000 }; // PULL: USB_AUDIO_FRAMES, 8 ms
static int net;
static const uint8_t tkey[32] = {1, 2, 3};
static uint32_t net_counter, next_ssrc = 5000;
static unsigned rng = 1;
static unsigned rnd(unsigned n) { rng = rng * 1664525u + 1013904223u; return (rng >> 8) % n; }

typedef struct {
    const char *name;
    int seconds;
    int jitter_ms;    // each packet is up to this late
    int loss_pct;
    int swap_every;   // every nth packet arrives after the next one
    int stall_ms;     // the engine thread is held up this long once a second
    double pull_ppm;  // the headset's clock against ours
    int talk_ms, rest_ms; // rest_ms 0: talks all the time
    int burst_ms;         // every 5 s the network holds everything this long, then delivers it at once
} scene;

typedef struct {
    unsigned blocks, short_blocks, silent_ms, clicks, dropped;
} result;

static void net_send(uint16_t sq, uint32_t ssrc, const uint8_t *b, size_t n)
{
    uint8_t plain[VAU_MAX_PKT], out[VAU_MAX_PKT];
    vau_rtp_header(plain, sq, sq * 960u, ssrc);
    memcpy(plain + 12, b, n);
    const size_t m = voice_gcm_seal(tkey, net_counter++, plain, 12 + n, out, sizeof out);
    assert(m && send(net, out, m, 0) == (ssize_t)m);
}

static result run(const scene *s)
{
    static struct { long long at; int gone; } pkt[MAX_PKTS];
    const int total = s->seconds * 50;
    const uint32_t ssrc = next_ssrc++;
    char id[VAU_ID];
    snprintf(id, sizeof id, "%u", ssrc);
    vau_map_ssrc(ssrc, id);
    pthread_mutex_lock(&ext_mu);
    external_buffers_reset();
    pthread_mutex_unlock(&ext_mu);
    OpusEncoder *enc = vau_encoder_new();
    int16_t tone[VAU_FRAME], got[2 * PULL];
    static uint8_t body[MAX_PKTS][160];
    static int len[MAX_PKTS];
    const long long t0 = sim_us;
    rng = 1;
    assert(enc && total < MAX_PKTS);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(48000));
    const int period = s->talk_ms + s->rest_ms;
#define TALKS(ms) (!s->rest_ms || (ms) % period < s->talk_ms)
    unsigned phase = 0;
    for (int i = 0; i < total; i++) {
        for (int k = 0; k < VAU_FRAME; k++, phase++)
            tone[k] = (int16_t)(9000 * sin(phase * 2 * 3.14159265 * 440 / 48000));
        len[i] = opus_encode(enc, tone, VAU_FRAME, body[i], sizeof body[i]);
        assert(len[i] > 0);
        pkt[i].at = t0 + i * 20000LL + (s->jitter_ms ? (long long)rnd((unsigned)s->jitter_ms + 1) * 1000 : 0);
        if (s->burst_ms && i * 20 % 5000 >= 2000 && i * 20 % 5000 < 2000 + s->burst_ms)
            pkt[i].at = t0 + (i * 20 / 5000 * 5000 + 2000 + s->burst_ms) * 1000LL;
        pkt[i].gone = (s->loss_pct && rnd(100) < (unsigned)s->loss_pct) || !TALKS(i * 20);
        if (s->swap_every && i % s->swap_every == s->swap_every - 1)
            pkt[i - 1].at = pkt[i].at + 500;
    }
    result r = {0};
    double pull_at = t0 + 3000;
    long long tick_at = t0 + 7000;
    const long long end = t0 + total * 20000LL;
    int first = 0, quiet = 0;
    double x1 = 0, x2 = 0;
    for (; sim_us < end; sim_us += 500) {
        for (int i = first; i < total && i < first + 12; i++)
            if (!pkt[i].gone && pkt[i].at <= sim_us) {
                net_send((uint16_t)i, ssrc, body[i], (size_t)len[i]);
                pkt[i].gone = 1;
            }
        while (first < total && pkt[first].gone)
            first++;
        // Held up once a second (not in the first, which would fill the queue by itself): the ticks due meanwhile run one after the other at the end of it, as in engine_main.
        while (sim_us >= tick_at && (sim_us - t0 < 1000000 || (sim_us - t0) % 1000000 >= s->stall_ms * 1000LL)) {
            pthread_mutex_lock(&mu);
            tick();
            pthread_mutex_unlock(&mu);
            tick_at += 20000;
        }
        while (pull_at <= sim_us) {
            const size_t n = vau_ext_playback(VAU_EXT_USB, got, PULL);
            const long long ms = (sim_us - t0) / 1000;
            // The first 300 ms of talking fill the buffers; the last 200 ms may still be on their way.
            const long long in = s->rest_ms ? ms % period : ms;
            if (TALKS(ms) && in > 300 && (!s->rest_ms || in < s->talk_ms)) {
                r.blocks++;
                if (n < PULL) {
                    r.short_blocks++;
                    r.silent_ms += (unsigned)(PULL - n) / 48;
                }
            }
            // A 440 Hz sine goes on smoothly: x[n] = 2 cos(w) x[n-1] - x[n-2]. A cut or a splice does not.
            memset(got + 2 * n, 0, (PULL - n) * 4);
            for (int k = 0; k < PULL; k++) {
                const double x = got[2 * k], off = fabs(x - 2 * cos(2 * 3.14159265 * 440 / 48000) * x1 + x2);
                if (quiet > 0)
                    quiet--;
                else if (off > 1500 && TALKS(ms) && in > 300 && (!s->rest_ms || in < s->talk_ms)) {
                    r.clicks++;
                    quiet = 480; // one click, not its every sample
                }
                x2 = x1, x1 = x;
            }
            pull_at += 8000.0 * (1 + s->pull_ppm / 1e6);
        }
    }
    r.dropped = (unsigned)ext_out.playback_dropped_frames;
    opus_encoder_destroy(enc);
    vau_forget_user(id);
    sim_us += 1000000;
    return r;
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    char dir[] = "/tmp/dcord-pacing-XXXXXX";
    const unsigned char raw[32] = {0};
    assert(mkdtemp(dir) && core_key_make(dir, raw) == 0);
    prefs_load(dir, 1);
    int fds[2], big = 4 << 20;
    enc_opus = vau_encoder_new();
    assert(enc_opus && socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
    net = fds[1];
    setsockopt(net, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    assert(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0);
    vau_attach(fds[0], tkey, 42, "900", 0);
    vau_set_flags(1, 0);
    assert(vau_ext_acquire(VAU_EXT_USB) && vau_ext_selected_out(VAU_EXT_USB));

    static const scene scenes[] = {
        {.name = "steady network", .seconds = 60},
        {.name = "jitter up to 30 ms", .seconds = 60, .jitter_ms = 30},
        {.name = "jitter up to 50 ms", .seconds = 60, .jitter_ms = 50},
        {.name = "2 % loss", .seconds = 60, .loss_pct = 2},
        {.name = "2 % loss and 30 ms jitter", .seconds = 60, .loss_pct = 2, .jitter_ms = 30},
        {.name = "every 25th packet swapped", .seconds = 60, .swap_every = 25},
        {.name = "engine held up 35 ms each second", .seconds = 60, .stall_ms = 35},
        {.name = "headset clock 200 ppm fast, 1 s pauses", .seconds = 600, .pull_ppm = -200, .talk_ms = 9000, .rest_ms = 1000},
        {.name = "headset clock 200 ppm slow, 1 s pauses", .seconds = 600, .pull_ppm = 200, .talk_ms = 9000, .rest_ms = 1000},
        {.name = "headset clock 200 ppm fast, no pause", .seconds = 780, .pull_ppm = -200},
        {.name = "headset clock 200 ppm slow, no pause", .seconds = 780, .pull_ppm = 200},
        {.name = "network holds 90 ms every 5 s", .seconds = 60, .burst_ms = 90},
    };
    int bad = 0;
    // A speaker who reconnects has a new SSRC and a new sequence: its packets are not "late" against the old one's.
    {
        uint8_t body[160];
        int16_t tone[VAU_FRAME] = {0};
        OpusEncoder *enc = vau_encoder_new();
        const int n = opus_encode(enc, tone, VAU_FRAME, body, sizeof body);
        assert(n > 0);
        vau_map_ssrc(4001, "4001");
        net_send(1000, 4001, body, (size_t)n);
        pthread_mutex_lock(&mu);
        rx();
        pthread_mutex_unlock(&mu);
        vau_map_ssrc(4002, "4001");
        st_late_pkts = st_decoded = 0;
        for (int i = 0; i < 10; i++)
            net_send((uint16_t)(980 + i), 4002, body, (size_t)n);
        pthread_mutex_lock(&mu);
        rx();
        pthread_mutex_unlock(&mu);
        printf("%-4s a new SSRC starts a new sequence: %u of 10 packets decoded, %u called late\n",
               st_decoded == 10 ? "ok" : "FAIL", st_decoded, st_late_pkts);
        bad += st_decoded != 10;
        opus_encoder_destroy(enc);
        vau_forget_user("4001");
    }
    const int ssrc_bad = bad;
    for (unsigned i = 0; i < sizeof scenes / sizeof *scenes; i++) {
        const result r = run(&scenes[i]);
        const int ok = r.short_blocks == 0 && r.dropped == 0 && r.clicks == 0;
        printf("%-4s %-40s %6u blocks while talking, %4u short (%5u ms of silence), %u clicks, %u frames dropped\n",
               ok ? "ok" : "FAIL", scenes[i].name, r.blocks, r.short_blocks, r.silent_ms, r.clicks, r.dropped);
        bad += !ok;
    }
    printf("audio pacing: %d of %u scenes failed\n", bad - ssrc_bad, (unsigned)(sizeof scenes / sizeof *scenes));
    return bad != 0;
}
