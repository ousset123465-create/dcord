// SPDX-License-Identifier: AGPL-3.0-or-later
// 20 and 40 cameras in one call through the real engine (voice_audio.c) with real H.264 decoders. Every
// camera sends all the time, as if op 15 were ignored: the worst case. With the app's list (video_live.h)
// moving through the call, every camera gives a decoded picture, and at no moment are more than VLIVE_BUDGET
// decoders or reassemblers in use. Without a list (an older app) only the first few ever get one: the fault
// this replaced. Not covered: Discord's server, DAVE units, the console's CPU. Host only, host FFmpeg.
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#define log_printf cams_log // this file's own: it counts one line
#include "../src/voice_audio.c"

static unsigned replaced; // "stream replaced": a camera threw another one out
void log_printf(const char *fmt, ...)
{
    if (strstr(fmt, "decoder closed (%s)")) {
        va_list a;
        va_start(a, fmt);
        (void)va_arg(a, unsigned);
        replaced += !strcmp(va_arg(a, const char *), "stream replaced");
        va_end(a);
    }
}

#define MAX_CAMS 40
static const uint8_t tkey[32] = {1, 2, 3};
static int net;
static uint32_t net_counter;
static uint8_t clip[4 << 20];
static struct {
    size_t from, to;
} unit[600];
static int units;
static struct {
    uint16_t seq;
    uint32_t ts;
    int at; // the next unit; a keyframe request starts the clip again, as an encoder would answer it
} cam[MAX_CAMS];
static int sending;

static void emit(void *user, const uint8_t *p, size_t n, int marker)
{
    (void)user;
    uint8_t plain[1500], out[1500];
    memset(plain, 0, 12);
    vau_rtp_header(plain, cam[sending].seq++, cam[sending].ts, 9000u + 10u * (unsigned)sending);
    plain[1] = (uint8_t)(VRTP_PT_H264 | (marker ? 0x80 : 0));
    memcpy(plain + 12, p, n);
    const size_t m = voice_gcm_seal(tkey, net_counter++, plain, 12 + n, out, sizeof out);
    assert(m);
    pthread_mutex_lock(&mu);
    assert(video_take(out, m)); // what rx() does with a datagram
    pthread_mutex_unlock(&mu);
}

static void load_clip(const char *path)
{
    FILE *f = fopen(path, "rb");
    assert(f);
    const size_t n = fread(clip, 1, sizeof clip, f);
    fclose(f);
    size_t pos = 0, len, start = 0;
    for (const uint8_t *nal = h264_next_nal(clip, n, &pos, &len); nal && len && units < 600;) {
        size_t l2;
        const uint8_t *next = h264_next_nal(clip, n, &pos, &l2);
        if ((nal[0] & 0x1f) == 1 || (nal[0] & 0x1f) == 5) {
            unit[units].from = start;
            start = unit[units++].to = (size_t)(nal - clip) + len;
        }
        nal = next;
        len = l2;
    }
    assert(units > 5);
}

static char ids[MAX_CAMS][VAU_ID];
static int got[MAX_CAMS], most_dec, most_rx;

// ms of every camera sending at 15 fps; counts who has a picture and how much is open.
static void run(int cams, int ms)
{
    static uint8_t nv12[320 * 180 * 3 / 2];
    for (const int64_t end = now_ms() + ms; now_ms() < end;) {
        const int64_t t0 = now_ms();
        for (int i = 0; i < cams; i++) {
            sending = i;
            h264_packetize(clip + unit[cam[i].at].from, unit[cam[i].at].to - unit[cam[i].at].from, VOICE_VIDEO_MTU, emit, NULL);
            cam[i].at = (cam[i].at + 1) % units;
            cam[i].ts += 6000;
            if (i % 4 == 3)
                usleep(500); // spread, as the network does: 40 at once would only test the queue
        }
        uint8_t in[200], plain[200];
        for (ssize_t r; (r = recv(net, in, sizeof in, MSG_DONTWAIT)) > 0;)
            if (voice_gcm_open_rtcp(tkey, in, (size_t)r, plain, sizeof plain) == 12 && plain[1] == 206) {
                const uint32_t s = (uint32_t)plain[8] << 24 | (uint32_t)plain[9] << 16 | (uint32_t)plain[10] << 8 | plain[11];
                if (s >= 9000 && (s - 9000) / 10 < MAX_CAMS)
                    cam[(s - 9000) / 10].at = 0;
            }
        for (int i = 0; i < cams; i++) {
            vau_video_frame_info info;
            got[i] |= vau_video_latest_frame(ids[i], 0, nv12, sizeof nv12, &info) == 1 && info.width == 320;
        }
        const int open = vdec_open_count();
        most_dec = open > most_dec ? open : most_dec;
        int used = 0;
        pthread_mutex_lock(&vq_mu);
        for (int i = 0; i < VDEC_CAMERAS; i++)
            used += vslots[i].used;
        pthread_mutex_unlock(&vq_mu);
        most_rx = used > most_rx ? used : most_rx;
        const int64_t left = t0 + 66 - now_ms();
        if (left > 0)
            usleep((useconds_t)left * 1000);
    }
}

static double cpu_s(void)
{
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

static void call(int cams)
{
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
    net = fds[1];
    vau_attach(fds[0], tkey, 42, "900", 0);
    vau_video_enable(1);
    assert(video_on);
    memset(got, 0, sizeof got);
    for (int i = 0; i < cams; i++) { // what op 12 says of each
        voice_video_user u = {.audio_ssrc = 1u + (unsigned)i, .video_ssrc = 9000u + 10u * (unsigned)i, .rtx_ssrc = 9001u + 10u * (unsigned)i,
                              .n_streams = 1};
        u.streams[0].ssrc = u.video_ssrc, u.streams[0].rtx_ssrc = u.rtx_ssrc;
        snprintf(ids[i], sizeof ids[i], "%d", 1000 + i);
        snprintf(u.user_id, sizeof u.user_id, "%s", ids[i]);
        vau_video_map(&u);
        cam[i].at = i % units;
    }
    assert(vmap_used() == cams);
    most_dec = most_rx = 0;
    replaced = 0;
}

static int reached(int cams)
{
    int n = 0;
    for (int i = 0; i < cams; i++)
        n += got[i];
    return n;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    char dir[] = "/tmp/dcord-cams-XXXXXX";
    assert(mkdtemp(dir));
    prefs_load(dir, 1);
    assert(prefs_set("video_mode", VMODE_FULL) == 0);
    vau_video_set_mode(VMODE_FULL);
    atomic_store(&video_focus_bypass, 0);
    load_clip(argc > 1 ? argv[1] : "tests/data/video-320x180-high.h264");
    vau_video_focus_beat(1);

    for (int cams = 20; cams <= MAX_CAMS; cams += 20) {
        // The app's list, page by page through everybody.
        call(cams);
        const double c0 = cpu_s();
        const int64_t t0 = now_ms();
        for (int from = 0; from < cams; from += VLIVE_BUDGET) {
            char list[VLIVE_BUDGET * VLIVE_ID] = "";
            for (int i = from; i < from + VLIVE_BUDGET && i < cams; i++) {
                if (i > from)
                    strcat(list, ",");
                strcat(list, ids[i]); // VLIVE_BUDGET ids of less than VLIVE_ID - 1 characters
            }
            vau_video_set_live(list);
            vau_video_focus_beat(1);
            run(cams, 1500);
            for (int i = from; i < from + VLIVE_BUDGET && i < cams; i++)
                assert(got[i] && vau_video_live(ids[i]) == 1);
        }
        printf("%d cameras sending, the app's list: %d of %d gave a picture, at most %d decoders and %d slots of %d, "
               "%u thrown out by another, %.0f %% of one core\n", cams, reached(cams), cams, most_dec, most_rx, VLIVE_BUDGET,
               replaced, 100.0 * (cpu_s() - c0) * 1000.0 / (double)(now_ms() - t0));
        assert(reached(cams) == cams && most_dec <= VLIVE_BUDGET && most_rx <= VLIVE_BUDGET && most_dec > 0 && !replaced);
        // One camera alone (the viewer), then nobody: every other decoder closes.
        vau_video_set_live(ids[cams - 1]);
        run(cams, 600);
        assert(vdec_open_count() == 1);
        vau_video_set_live("");
        run(cams, 300);
        assert(vdec_open_count() == 0 && vau_video_live(ids[0]) == 0);
        vau_detach();
        usleep(60000);

        // No list, as the app was before: the first come keep the places, or throw each other out.
        call(cams);
        vau_video_set_live(NULL);
        assert(vau_video_live(ids[0]) == -1);
        vau_video_focus_beat(1);
        run(cams, 3000);
        printf("%d cameras sending, no list (before):   %d of %d gave a picture, at most %d decoders, %u thrown out by another\n",
               cams, reached(cams), cams, most_dec, replaced);
        assert(most_dec <= VLIVE_BUDGET);
        vau_detach();
        usleep(60000);
    }
    puts("camera budget: 20 and 40 cameras all reachable, never more decoders than the budget. All passed");
    return 0;
}
