// SPDX-License-Identifier: AGPL-3.0-or-later
// A call of 2 to 20 people through the real engine (src/voice_audio.c) on a simulated clock: how late each
// voice is heard, from the moment its sender made the frame to the moment the app's audio thread plays it.
// Every person talks in spurts (Discord sends nothing between them, after five silence frames), their packets
// come with network jitter, the engine tick is scheduled exactly as engine_main does it (late ticks run back to
// back, more than 100 ms behind starts again from now) and the engine is held up now and then (the voice thread or
// the overlay holding mu: a DAVE commit, a prefs save). The app side is modelled from app/src/audio/mixer.cpp
// pull_voice: prime at 60 ms, keep the latest 100 ms once more than 200 ms has piled up, unprime on a dry read.
// Printed per call size: the CPU time one engine tick takes on this host and the end-to-end delay (mean, p95, the
// last 10 s), with the queues on the way: each speaker's queue (vau_fifo), the core's output, the app's ring.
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

enum { SECONDS = 120, FRAMES = SECONDS * 50, POOL = 250, GRAIN = 256, MAXN = 20 };
enum { APP_PRIME = 2880, APP_KEEP = 4800, APP_MAX = 9600, APP_CAP = 1 << 14 }; // mixer.hpp, voice_audio.hpp
static int net, app_end;
static const uint8_t tkey[32] = {1, 2, 3};
static uint32_t net_counter;
static unsigned rng = 1;
static unsigned rnd(unsigned n) { rng = rng * 1664525u + 1013904223u; return (rng >> 8) % n; }
static uint8_t body[POOL][200];
static int body_len[POOL];
static const uint8_t silence_frame[3] = {0xf8, 0xff, 0xfe};

static double wall_us(void)
{
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void net_send(uint16_t sq, uint32_t ssrc, const uint8_t *b, size_t n)
{
    uint8_t plain[VAU_MAX_PKT], out[VAU_MAX_PKT];
    vau_rtp_header(plain, sq, sq * 960u, ssrc);
    memcpy(plain + 12, b, n);
    const size_t m = voice_gcm_seal(tkey, net_counter++, plain, 12 + n, out, sizeof out);
    assert(m && send(net, out, m, 0) == (ssize_t)m);
}

typedef struct {
    long long at;     // arrival (sim us)
    uint16_t seq;
    uint8_t kind;     // 0 nothing sent, 1 voice, 2 silence frame
    uint8_t gone;
} pkt_t;

typedef struct {
    double mean_ms, p95_ms, late_mean_ms, peer_q_ms, max_peer_q_ms, out_ms, app_ms, tick_us, budget_hits;
    unsigned late_ticks, socket_max, dropped_app;
} result;

// Output frames the core sent to the app, in order: when it was mixed and how old its voices already were.
typedef struct {
    long long mixed_us;
    double voice_age_us; // mean over the voices in it of (mix time - when their sender made the frame)
    int voices;
    int left;            // samples of it not yet played or dropped
} tag_t;
static tag_t tags[FRAMES * 2];
static int tag_head, tag_count;

static int cmp_d(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static size_t link_pending; // bytes the app's link thread read and has not put in its ring yet

// What the core sent the app since the last call (the link thread reads at once).
static ssize_t app_link(void)
{
    static uint8_t buf[1 << 16];
    ssize_t total = 0, got;
    while ((got = recv(app_end, buf, sizeof buf, MSG_DONTWAIT)) > 0)
        total += got;
    link_pending += (size_t)total;
    return total;
}

// The link thread writes into the app's ring (StreamRing::write keeps the oldest; what does not fit is lost).
static void link_into_ring(int *app_avail, unsigned *app_dropped)
{
    app_link();
    int frames = (int)(link_pending / 4);
    link_pending %= 4;
    const int room = APP_CAP - *app_avail;
    if (frames > room) {
        int lose = frames - room;
        *app_dropped += (unsigned)lose;
        for (int t = tag_head + tag_count - 1; lose > 0 && t >= tag_head; t--) { // the newest go
            const int k = lose < tags[t].left ? lose : tags[t].left;
            tags[t].left -= k;
            lose -= k;
        }
        frames = room;
    }
    *app_avail += frames;
}

typedef struct {
    int stall_ms, stall_every_ms, jitter_ms;
} scene;

static result run(int n, const scene *sc)
{
    static pkt_t pk[MAXN][FRAMES];
    static uint32_t ssrcs[MAXN];
    static double lat[FRAMES * MAXN * 2];
    static int last_seq_seen[MAXN];
    unsigned nlat = 0;
    char id[MAXN][VAU_ID];
    const long long t0 = sim_us;
    rng = 7;
    for (int p = 0; p < n; p++) {
        ssrcs[p] = 7000 + (uint32_t)p;
        snprintf(id[p], sizeof id[p], "%u", ssrcs[p]);
        vau_map_ssrc(ssrcs[p], id[p]);
        // Spurts of 1.5 to 4 s, pauses of 2 to 8 s (about a third of the time each), five silence frames after each.
        int f = (int)rnd(300), sil = 0;
        for (int i = 0; i < FRAMES; i++)
            pk[p][i].kind = 0;
        while (f < FRAMES) {
            const int talk = 75 + (int)rnd(126), rest = 100 + (int)rnd(301);
            for (int i = 0; i < talk && f < FRAMES; i++, f++)
                pk[p][f].kind = 1;
            for (sil = 0; sil < 5 && f < FRAMES; sil++, f++)
                pk[p][f].kind = 2;
            f += rest;
        }
        for (int i = 0; i < FRAMES; i++) {
            pk[p][i].seq = (uint16_t)i;
            pk[p][i].gone = !pk[p][i].kind;
            // Each packet up to jitter_ms late, never before the one sent ahead of it (a queue on the path, no reordering).
            pk[p][i].at = t0 + i * 20000LL + (long long)rnd((unsigned)sc->jitter_ms * 1000u + 1);
            if (i && pk[p][i].at < pk[p][i - 1].at)
                pk[p][i].at = pk[p][i - 1].at;
        }
        last_seq_seen[p] = -1;
    }
    tag_head = tag_count = 0;
    double tick_us_sum = 0;
    unsigned ticks = 0, socket_max = 0, late0 = st_late_ticks, budget0 = st_budget_hits;
    double peer_q_sum = 0, peer_q_max = 0, out_sum = 0, app_sum = 0, app_n = 0;
    unsigned peer_q_n = 0, out_n = 0;
    // app side
    int app_avail = 0, app_primed = 0;
    unsigned app_dropped = 0;
    double app_pull_at = t0 + 2000;
    // engine_main's schedule
    long long next = t0 + 7000, stall_until = 0;
    int first[MAXN] = {0};
    const long long end = t0 + FRAMES * 20000LL;
    const long long late_from = end - 10000000LL; // the last 10 s
    double late_sum = 0;
    unsigned late_n = 0;
    for (; sim_us < end; sim_us += 250) {
        // the network
        for (int p = 0; p < n; p++) {
            for (int i = first[p]; i < FRAMES && i < first[p] + 12; i++)
                if (!pk[p][i].gone && pk[p][i].at <= sim_us) {
                    const int b = i % POOL;
                    if (pk[p][i].kind == 1)
                        net_send(pk[p][i].seq, ssrcs[p], body[b], (size_t)body_len[b]);
                    else
                        net_send(pk[p][i].seq, ssrcs[p], silence_frame, sizeof silence_frame);
                    pk[p][i].gone = 1;
                }
            while (first[p] < FRAMES && pk[p][first[p]].gone)
                first[p]++;
        }
        // The engine is held up for stall_ms every stall_every_ms (not in the first 2 s).
        if (sc->stall_ms && sim_us - t0 > 2000000 && (sim_us - t0) % (sc->stall_every_ms * 1000LL) == 0)
            stall_until = sim_us + sc->stall_ms * 1000LL;
        while (sim_us >= next && sim_us >= stall_until) {
            // engine_main: next += TICK_MS; left = next - now; > 0 sleeps; < -100 starts from now
            pthread_mutex_lock(&mu);
            const size_t out_before = out_len;
            engine_behind_ms = (sim_us - next) / 1000; // as engine_main sets it
            const double w0 = wall_us();
            tick();
            tick_us_sum += wall_us() - w0;
            ticks++;
            // how late is each voice just mixed (vau_fifo holds that speaker's frames in sequence order)
            double age = 0;
            int voices = 0;
            for (int i = 0; i < MAX_PEERS; i++) {
                peer *pp = &peers[i];
                if (!pp->used || !pp->seq_ok)
                    continue;
                int p = (int)(pp->ssrc - 7000);
                if (p < 0 || p >= n)
                    continue;
                if (pp->fifo.primed || pp->fifo.count) {
                    const double q = pp->fifo.count * 20.0;
                    peer_q_sum += q;
                    peer_q_n++;
                    peer_q_max = q > peer_q_max ? q : peer_q_max;
                }
                // the frame popped this tick: the newest decoded minus what is still queued
                const int played = (int)pp->seq - pp->fifo.count;
                if (played > last_seq_seen[p] && pk[p][played].kind == 1) {
                    age += (double)(sim_us - (t0 + played * 20000LL));
                    voices++;
                }
                if (played > last_seq_seen[p])
                    last_seq_seen[p] = played;
            }
            pthread_mutex_unlock(&mu);
            out_sum += out_len / 192.0;
            out_n++;
            // Frames this tick put out: what reached the app's socket plus what grew in out_buf (stats() resets st_mixed).
            const ssize_t sent = app_link();
            const long long put = (long long)sent + (long long)out_len - (long long)out_before;
            assert(put % OUT_FRAME_BYTES == 0 && put >= 0 && put <= OUT_FRAME_BYTES);
            if (put) {
                assert(tag_count < (int)(sizeof tags / sizeof *tags) - tag_head);
                tags[tag_head + tag_count++] = (tag_t){sim_us, voices ? age / voices : 0, voices, VAU_FRAME};
            }
            next += TICK_MS * 1000;
            if (next - sim_us < -100000)
                next = sim_us;
        }
        link_into_ring(&app_avail, &app_dropped);
        // the app's audio thread: GRAIN frames every GRAIN / 48 ms
        while (app_pull_at <= sim_us) {
            if (app_avail > APP_MAX) { // keep_latest(APP_KEEP): the oldest goes
                int lose = app_avail - APP_KEEP;
                app_dropped += (unsigned)lose;
                app_avail = APP_KEEP;
                while (lose > 0 && tag_count) {
                    tag_t *t = &tags[tag_head];
                    const int k = lose < t->left ? lose : t->left;
                    t->left -= k;
                    lose -= k;
                    if (!t->left)
                        tag_head++, tag_count--;
                }
            }
            if (app_primed) // while it plays: an idle, empty ring says nothing about delay
                app_sum += app_avail / 48.0, app_n++;
            if (!app_primed && app_avail >= APP_PRIME)
                app_primed = 1;
            if (app_primed) {
                int want = GRAIN;
                const int got = app_avail < want ? app_avail : want;
                app_avail -= got;
                if (got < want)
                    app_primed = 0;
                int take = got;
                while (take > 0 && tag_count) {
                    tag_t *t = &tags[tag_head];
                    if (t->left == VAU_FRAME && t->voices) { // its first sample plays now
                        const double ms = (t->voice_age_us + (sim_us - t->mixed_us)) / 1000.0;
                        lat[nlat++] = ms;
                        if (getenv("CS_DEBUG") && n == atoi(getenv("CS_DEBUG")) && sim_us >= late_from)
                            printf("dbg t=%lld voice_age=%.1f mixwait=%.1f voices=%d app=%d\n", (sim_us - t0) / 1000,
                                   t->voice_age_us / 1000, (sim_us - t->mixed_us) / 1000.0, t->voices, app_avail);
                        if (sim_us >= late_from)
                            late_sum += ms, late_n++;
                    }
                    const int k = take < t->left ? take : t->left;
                    t->left -= k;
                    take -= k;
                    if (!t->left)
                        tag_head++, tag_count--;
                }
            }
            app_pull_at += GRAIN * 1000000.0 / 48000;
        }
        if (tag_head > FRAMES) { // compact
            memmove(tags, tags + tag_head, (size_t)tag_count * sizeof *tags);
            tag_head = 0;
        }
    }
    result r = {0};
    qsort(lat, nlat, sizeof *lat, cmp_d);
    double sum = 0;
    for (unsigned i = 0; i < nlat; i++)
        sum += lat[i];
    r.mean_ms = nlat ? sum / nlat : 0;
    r.p95_ms = nlat ? lat[nlat * 95 / 100] : 0;
    r.late_mean_ms = late_n ? late_sum / late_n : 0;
    r.peer_q_ms = peer_q_n ? peer_q_sum / peer_q_n : 0;
    r.max_peer_q_ms = peer_q_max;
    r.out_ms = out_n ? out_sum / out_n : 0;
    r.app_ms = app_n ? app_sum / app_n : 0;
    r.tick_us = ticks ? tick_us_sum / ticks : 0;
    r.late_ticks = st_late_ticks - late0;
    r.budget_hits = st_budget_hits - budget0;
    r.socket_max = socket_max;
    r.dropped_app = app_dropped;
    for (int p = 0; p < n; p++)
        vau_forget_user(id[p]);
    // drain what is left
    for (int i = 0; i < 200; i++) {
        sim_us += 20000;
        pthread_mutex_lock(&mu);
        tick();
        pthread_mutex_unlock(&mu);
        app_link();
        link_pending = 0;
    }
    sim_us += 2000000;
    return r;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    char dir[] = "/tmp/dcord-callscale-XXXXXX";
    const unsigned char raw[32] = {0};
    assert(mkdtemp(dir) && core_key_make(dir, raw) == 0);
    prefs_load(dir, 1);
    int fds[2], app[2], big = 8 << 20;
    enc_opus = vau_encoder_new();
    assert(enc_opus && socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
    net = fds[1];
    setsockopt(net, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    setsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    assert(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0);
    // The app: connected and taking playback (route_client(ROUTE_APP) without the relay)
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, app) == 0);
    assert(fcntl(app[0], F_SETFL, O_NONBLOCK) == 0 && fcntl(app[1], F_SETFL, O_NONBLOCK) == 0);
    setsockopt(app[0], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    setsockopt(app[1], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    app_end = app[1];
    vau_attach(fds[0], tkey, 42, "900", 0);
    vau_set_flags(1, 0);
    pthread_mutex_lock(&mu);
    audio_clients.app.fd = app[0];
    client_flags();
    external_select();
    pthread_mutex_unlock(&mu);
    assert(output_owner == ROUTE_APP && output_fd == app[0]);

    OpusEncoder *enc = vau_encoder_new();
    assert(enc);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));
    unsigned phase = 0;
    for (int i = 0; i < POOL; i++) {
        int16_t tone[VAU_FRAME];
        for (int k = 0; k < VAU_FRAME; k++, phase++)
            tone[k] = (int16_t)(6000 * sin(phase * 2 * 3.14159265 * 220 / 48000) + (int)rnd(2000) - 1000);
        body_len[i] = opus_encode(enc, tone, VAU_FRAME, body[i], sizeof body[i]);
        assert(body_len[i] > 0);
    }
    opus_encoder_destroy(enc);

    // Held up 90 ms every 2 s: engine_main runs the missed ticks back to back. Held up 250 ms every 5 s: more than
    // 100 ms behind, it starts again from now. (voice.c runs DAVE's proposals, commits and welcomes under this mutex.)
    static const scene scenes[] = {{.stall_ms = 90, .stall_every_ms = 2000, .jitter_ms = 30},
                                   {.stall_ms = 250, .stall_every_ms = 5000, .jitter_ms = 30}};
    static const int sizes[] = {2, 5, 10, 15, 20};
    int bad = 0;
    double t2 = 0, t20 = 0;
    for (unsigned c = 0; c < sizeof scenes / sizeof *scenes; c++) {
        scene sc = scenes[c];
        if (argc > 2)
            sc.jitter_ms = atoi(argv[1]), sc.stall_ms = atoi(argv[2]);
        printf("call scale: %d s per size, jitter up to %d ms, engine held %d ms every %d ms\n", SECONDS, sc.jitter_ms,
               sc.stall_ms, sc.stall_every_ms);
        printf("%5s %9s %9s %9s %10s %11s %9s %9s %9s\n", "peers", "mean ms", "p95 ms", "last10s", "speaker q",
               "speaker max", "app ring", "tick us", "app drop");
        result first = {0};
        for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
            const result r = run(sizes[i], &sc);
            // A bigger call may not be heard later (within 5 ms of 2 people), and no voice over 100 ms on average with
            // 30 ms of jitter; each speaker's queue under 30 ms on average once the engine caught up.
            const int ok = (!i || r.mean_ms <= first.mean_ms + 5) && r.mean_ms <= 100;
            const int ok_q = r.peer_q_ms <= 30;
            printf("%-4s %3d %9.1f %9.1f %9.1f %8.1fms %9.1fms %7.1fms %9.1f %9u\n", ok && ok_q ? "ok" : "FAIL", sizes[i],
                   r.mean_ms, r.p95_ms, r.late_mean_ms, r.peer_q_ms, r.max_peer_q_ms, r.app_ms, r.tick_us, r.dropped_app);
            bad += !ok || !ok_q;
            if (!i)
                first = r;
            if (sizes[i] == 2)
                t2 = r.tick_us;
            if (sizes[i] == 20)
                t20 = r.tick_us;
        }
        if (argc > 2)
            break;
    }
    printf("engine tick cost per extra participant on this host: %.1f us\n", (t20 - t2) / 18);
    printf("call scale: %d rows failed\n", bad);
    return bad != 0;
}
