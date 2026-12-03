// SPDX-License-Identifier: AGPL-3.0-or-later
// 14 people in a call through the real engine (src/voice_audio.c) on a simulated clock: 14 speakers at
// once for 10 minutes, two cameras' packets, people coming and going. The heap stays flat, every tick
// mixes, every table stays in its bounds. The video thread and its decoders do not run here.
#undef NDEBUG
#include <assert.h>
#include <malloc.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static long long sim_ms = 1000000;
static int sim_clock(clockid_t id, struct timespec *t)
{
    (void)id;
    t->tv_sec = (time_t)(sim_ms / 1000);
    t->tv_nsec = (long)(sim_ms % 1000) * 1000000;
    return 0;
}
#define clock_gettime(id, t) sim_clock(id, t)
#include "../src/voice_audio.c"
#undef clock_gettime

enum { SPEAKERS = 14 };
static int net, app;
static const uint8_t tkey[32] = {1, 2, 3};
static uint32_t net_counter;

static void net_send(unsigned pt, uint16_t sq, uint32_t ssrc, const uint8_t *b, size_t n)
{
    uint8_t plain[VAU_MAX_PKT], out[VAU_MAX_PKT];
    vau_rtp_header(plain, sq, sq * 960u, ssrc);
    plain[1] = (uint8_t)pt;
    memcpy(plain + 12, b, n);
    const size_t m = voice_gcm_seal(tkey, net_counter++, plain, 12 + n, out, sizeof out);
    assert(m && send(net, out, m, 0) == (ssize_t)m);
}

static size_t heap(void) { return mallinfo2().uordblks + mallinfo2().hblkhd; }

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    char dir[] = "/tmp/dcord-stress-XXXXXX", k[CORE_KEY_LEN];
    const unsigned char raw[32] = {0};
    assert(mkdtemp(dir) && core_key_make(dir, raw) == 0);
    prefs_load(dir, 1);
    int err, fds[2], big = 4 << 20;
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    enc_opus = vau_encoder_new();
    assert(enc && enc_opus && socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
    net = fds[1];
    setsockopt(net, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    vq = calloc(VQ_SLOTS, sizeof *vq);
    assert(vq);
    vau_attach(fds[0], tkey, 42, "900", 0);
    vau_set_flags(1, 0);
    video_on = 1;
    vau_video_focus_beat(1);
    for (int i = 0; i < SPEAKERS; i++) {
        char id[VAU_ID];
        snprintf(id, sizeof id, "%d", 1000 + i);
        vau_expect_user(id);
        vau_map_ssrc(8000u + (unsigned)i, id);
    }
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    pending_fd = fds[0];
    pending_usb = 0;
    pending_ms = now_ms();
    memset(k, '0', sizeof k);
    app = fds[1];
    assert(send(app, k, sizeof k, 0) == sizeof k);
    check_pending();

    int16_t tone[2 * VAU_FRAME];
    for (int i = 0; i < VAU_FRAME; i++)
        tone[2 * i] = tone[2 * i + 1] = (int16_t)(i % 100 < 50 ? 900 : -900);
    uint8_t opus[1000], junk[1100] = {0x41};
    unsigned mixed = 0, decoded = 0, budget = 0, frames = 0, max_peers = 0;
    unsigned long long heard = 0;
    size_t base = 0, peak = 0;
    const int ticks = 10 * 60 * 50;
    for (int t = 0; t < ticks; t++) {
        const int n = opus_encode(enc, tone, VAU_FRAME, opus, sizeof opus);
        assert(n > 0);
        for (int i = 0; i < SPEAKERS; i++)
            net_send(VAU_RTP_PT, (uint16_t)t, 8000u + (unsigned)i, opus, (size_t)n);
        for (int i = 0; i < 2 * (t % 50 ? 2 : 60); i++) // two cameras, a keyframe burst a second
            net_send(VRTP_PT_H264, (uint16_t)i, 9000u + (unsigned)i % 2, junk, sizeof junk);
        if (t % 250 == 249) { // every 5 s someone leaves and comes back with another ssrc number
            char id[VAU_ID];
            snprintf(id, sizeof id, "%d", 1000 + t / 250 % SPEAKERS);
            vau_forget_user(id);
            vau_map_ssrc(8000u + (unsigned)(t / 250 % SPEAKERS), id);
            for (int u = 0; u < 3; u++) { // and cameras are announced again and again (op 12)
                voice_video_user v = {.audio_ssrc = 1, .video_ssrc = 9000u + (unsigned)u, .rtx_ssrc = 9100u + (unsigned)u};
                snprintf(v.user_id, sizeof v.user_id, "%d", 1000 + u);
                vau_video_map(&v);
            }
        }
        sim_ms += TICK_MS;
        if (t % 50 == 0)
            vau_video_focus_beat(1);
        const unsigned m0 = media.audio_ok;
        pthread_mutex_lock(&mu);
        const unsigned x0 = st_mixed, b0 = st_budget_hits;
        tick();
        mixed += st_mixed >= x0 ? st_mixed - x0 : 1; // stats() starts its counters again every 5 s
        budget += st_budget_hits > b0;
        pthread_mutex_unlock(&mu);
        decoded += media.audio_ok - m0;
        pthread_mutex_lock(&vq_mu);
        assert(vq_count <= VQ_SLOTS);
        vq_count = 0; // the video thread took them
        pthread_mutex_unlock(&vq_mu);
        uint8_t in[16384];
        ssize_t r;
        while ((r = recv(app, in, sizeof in, MSG_DONTWAIT)) > 0)
            heard += (unsigned long long)r;
        unsigned used = 0;
        for (int i = 0; i < MAX_PEERS; i++)
            used += peers[i].used != 0;
        max_peers = used > max_peers ? used : max_peers;
        if (t == 1000)
            base = heap(); // 20 s in: every decoder exists
        if (t > 1000 && t % 50 == 0 && heap() > peak)
            peak = heap();
        frames++;
    }
    printf("%d speakers, %d s: %u opened of %u sent, %u of %u ticks mixed, %llu frames reached the app, budget hit %u "
           "times, at most %u people in the table\n", SPEAKERS, ticks / 50, decoded, (unsigned)ticks * SPEAKERS, mixed,
           frames, heard / OUT_FRAME_BYTES, budget, max_peers);
    printf("heap after 20 s %zu B, highest later %zu B (growth %zd B, bound 262144)\n", base, peak, (ssize_t)peak - (ssize_t)base);
    assert(decoded == (unsigned)ticks * SPEAKERS && media.audio_bad == 0);
    assert(mixed + 10 >= frames && heard / OUT_FRAME_BYTES + 20 >= frames && budget == 0 && max_peers == SPEAKERS);
    assert((ssize_t)peak - (ssize_t)base < 262144);
    assert(vmap_used() == 3);

    // Past every ceiling: 150 people, 300 cameras. Refused quietly, the first ones are still heard.
    for (int i = 0; i < 300; i++) {
        char id[VAU_ID];
        snprintf(id, sizeof id, "%d", 5000 + i);
        if (i < 150)
            vau_map_ssrc(20000u + (unsigned)i, id);
        voice_video_user v = {.audio_ssrc = 1, .video_ssrc = 30000u + (unsigned)i, .rtx_ssrc = 40000u + (unsigned)i};
        snprintf(v.user_id, sizeof v.user_id, "%d", 5000 + i);
        vau_video_map(&v);
    }
    const unsigned ok0 = media.audio_ok;
    for (int t = 0; t < 300; t++) {
        const int n = opus_encode(enc, tone, VAU_FRAME, opus, sizeof opus);
        net_send(VAU_RTP_PT, (uint16_t)(ticks + t), 8000, opus, (size_t)n);
        sim_ms += TICK_MS;
        pthread_mutex_lock(&mu);
        tick();
        pthread_mutex_unlock(&mu);
        uint8_t in[16384];
        while (recv(app, in, sizeof in, MSG_DONTWAIT) > 0) {}
    }
    assert(vmap_used() == VMAP_MAX && media.audio_ok - ok0 == 300);
    puts("voice stress: 14 speakers for 10 minutes, heap flat, mixer on every tick, full tables refuse quietly. All passed");
    return 0;
}
