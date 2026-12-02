// SPDX-License-Identifier: AGPL-3.0-or-later
// Posted videos (src/video_mp4.h, video_file.h, video_file.c): the clock (loaded -> ready -> playing
// -> ended, and what the app leaving the screen does), the demuxer on real files, the sound as PCM,
// and the whole player against the real H.264 and AAC decoders. Host only.
// Vectors: tests/data/clip-*.mp4, made by tests/data/make-clips.sh (ffmpeg, libx264, aac).
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static int mode = 1; // VMODE_THUMBS
#include "voice_video.h"
static const vau_video_source *source;
void vau_video_set_source(const vau_video_source *s) { source = s; }
int vau_video_mode(void) { return mode; }
int (*vn_other_decode)(const uint8_t *, size_t, int16_t **, size_t *);

#include "../src/video_file.c"

void log_printf(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    printf("  log: ");
    vprintf(fmt, a);
    puts("");
    va_end(a);
}

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("missing %s\n", path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    rewind(f);
    uint8_t *b = malloc(*n);
    assert(fread(b, 1, *n, f) == *n);
    fclose(f);
    return b;
}

static void clock_states(void)
{
    vfile_clock c = {0};
    assert(c.state == VFILE_NONE && vfile_clock_ask(&c, 5) == 0 && vfile_clock_at(&c, 5) == -1);
    vfile_clock_load(&c, 2000); // downloaded
    assert(c.state == VFILE_READY && vfile_clock_at(&c, 100) == -1 && !vfile_clock_watched(&c, 100));
    assert(vfile_clock_ask(&c, 1000) == 1 && c.state == VFILE_PLAYING && vfile_clock_at(&c, 1000) == 0);
    assert(vfile_clock_ask(&c, 1050) == 0 && vfile_clock_at(&c, 1500) == 500 && vfile_clock_watched(&c, 1500));
    assert(!vfile_clock_watched(&c, 2100) && vfile_clock_at(&c, 2100) == 1100); // off the screen: not decoded, clock runs
    assert(vfile_clock_ask(&c, 2200) == 0 && vfile_clock_watched(&c, 2200));    // back: rejoins at 1200
    assert(vfile_clock_at(&c, 3000) == -1 && c.state == VFILE_ENDED);
    assert(vfile_clock_ask(&c, 3100) == 0 && c.state == VFILE_ENDED); // the end is the end until the next download
    vfile_clock_load(&c, 2000);
    assert(c.state == VFILE_READY);
    vfile_clock_load(&c, 0);
    assert(c.state == VFILE_NONE);
    puts("video file: clock none -> ready -> playing -> ended, off-screen pause of decoding, reload passed");
}

static void resampler(void)
{
    static float in[44100];
    static int16_t out[48001];
    for (int i = 0; i < 44100; i++)
        in[i] = 0.5f * sinf(2.0f * 3.14159265f * 1000.0f * (float)i / 44100.0f);
    assert(vfile_to_48k(in, 44100, 44100, out, 48001) == 48000);
    double err = 0;
    for (int i = 100; i < 47900; i++) {
        const double d = out[i] - 0.5 * 32767 * sin(2.0 * 3.14159265358979 * 1000.0 * i / 48000.0);
        err += d * d;
    }
    err = sqrt(err / 47800);
    printf("video file: 1 kHz 44.1 -> 48 kHz, %.1f dB below the tone\n", 20 * log10(0.5 * 32767 / sqrt(2) / err));
    assert(err < 40);
}

static void demux(const char *dir)
{
    char path[300];
    size_t n;
    mp4_file m;
    const struct {
        const char *name;
        unsigned w, h, orient, video, audio;
        int vok, aok;
    } t[] = {{"clip-landscape.mp4", 320, 180, 0, 30, 1, 1, 1}, {"clip-phone90.mp4", 320, 180, 1, 30, 1, 1, 1},
             {"clip-phone270.mp4", 320, 180, 3, 30, 0, 1, 0},  {"clip-hevc.mp4", 320, 180, 0, 5, 0, 0, 0}};
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        snprintf(path, sizeof path, "%s/%s", dir, t[i].name);
        uint8_t *f = slurp(path, &n);
        assert(mp4_is(f, n) && mp4_open(f, n, &m) == 0);
        printf("video file: %s %s %ux%u turn %d, %u video samples (%lld ms), sound %s %u samples\n", t[i].name,
               m.video.fourcc, m.width, m.height, vorient_degrees(m.orient), m.video.n, (long long)m.video.duration_us / 1000,
               m.audio.fourcc[0] ? m.audio.fourcc : "none", m.audio.n);
        assert(m.width == t[i].w && m.height == t[i].h && m.orient == t[i].orient && m.video.n == t[i].video);
        assert(m.video.duration_us > 990000 && m.video.duration_us < 1010000);
        assert(m.video.supported == t[i].vok && m.audio.supported == t[i].aok && (m.audio.n > 0) == (t[i].audio > 0));
        if (t[i].vok) {
            assert(m.video.s[0].key && m.video.s[0].pts_us == 0 && mp4_key_before(&m.video, -5) == 0);
            uint8_t *au = NULL;
            size_t cap = 0;
            for (unsigned k = 0; k < m.video.n; k++)
                assert(mp4_access_unit(&m, f, k, &au, &cap) > 4 && !au[0] && !au[1] && !au[2] && au[3] == 1);
            assert(vdec_nal_types(au, 5) != 0);
            free(au);
        }
        mp4_close(&m);
        // Someone else's data: every cut and 20,000 random byte errors, under the sanitizers.
        if (i == 1) {
            for (size_t k = 0; k < n; k += 7)
                if (mp4_open(f, k, &m) == 0)
                    mp4_close(&m);
            srand(1);
            unsigned opened = 0;
            uint8_t *bad = malloc(n), *au = NULL;
            size_t cap = 0;
            size_t moov = 0;
            while (moov + 4 < n && memcmp(f + moov, "moov", 4))
                moov++;
            for (int r = 0; r < 20000; r++) {
                memcpy(bad, f, n);
                for (int k = 0; k < 3; k++)
                    bad[moov + (size_t)rand() % (n - moov)] = (uint8_t)rand();
                if (mp4_open(bad, n, &m) == 0) {
                    opened++;
                    for (unsigned k = 0; m.video.supported && k < m.video.n; k += 9)
                        mp4_access_unit(&m, bad, k, &au, &cap);
                    mp4_close(&m);
                }
            }
            printf("video file: truncated at every 7th byte and 20000 corruptions (%u still opened): no fault\n", opened);
            free(bad);
            free(au);
        }
        free(f);
    }
}

// Plays a clip as the app does: the PCM first, then a frame request every 33 ms.
static void play(const char *dir, const char *name, unsigned ew, unsigned eh, int background)
{
    char path[300];
    size_t n, samples = 0;
    snprintf(path, sizeof path, "%s/%s", dir, name);
    uint8_t *f = slurp(path, &n);
    int16_t *pcm = NULL;
    assert(vn_other_decode(f, n, &pcm, &samples) == 0);
    free(f);
    double e = 0;
    for (size_t i = 0; i < samples; i++)
        e += (double)pcm[i] * pcm[i];
    const double rms = sqrt(e / (double)samples);
    free(pcm);
    printf("video file: %s gave %zu samples\n", name, samples);
    assert(samples > 45000 && samples < 60000 && source->decoding(VFILE_USER) && !source->decoding("333"));
    vdec_ring_info info;
    assert(source->latest("333", 0, NULL, 0, &info) == -2);
    uint8_t *nv12 = malloc(320 * 180 * 3 / 2);
    unsigned frames = 0, late = 0;
    uint64_t seq = 0;
    static unsigned long long worst;
    worst = 0;
    const int64_t t0 = vf_now();
    while (vf_now() - t0 < 1400) {
        if (background && vf_now() - t0 > 200 && vf_now() - t0 < 300)
            mode = 0; // the app left the screen: no pictures
        else if (background && vf_now() - t0 >= 600)
            mode = 1;
        if (source->latest(VFILE_USER, seq, nv12, 320 * 180 * 3 / 2, &info) == 1) {
            frames++;
            seq = info.seq;
            const int64_t shown = vf_now() - t0, due = info.pts / 1000;
            const int64_t off = shown > due ? shown - due : due - shown;
            if ((unsigned long long)off > worst)
                worst = (unsigned long long)off;
            late += off > 120;
            uint8_t reply[VFRAME_HEADER + 320 * 180 * 2];
            vframe_header h;
            assert(vframe_build_reply(nv12, info.width, info.height, info.keyframe, info.seq, info.at_ms, 0, 0, reply,
                                      sizeof reply) &&
                   vframe_header_decode(reply, sizeof reply, VFRAME_MAX_PAYLOAD, &h) == VFRAME_OK);
            assert(h.width == ew && h.height == eh);
        }
        usleep(33000);
    }
    for (int i = 0; i < 100 && source->decoding(VFILE_USER); i++)
        usleep(10000);
    assert(!source->decoding(VFILE_USER));
    printf("video file: played %s%s: %zu PCM samples (rms %.0f), %u pictures taken, sent as %ux%u, worst offset from the "
           "clock %llu ms, ended\n", name, background ? " (off screen for 0.4 s)" : "", samples, rms, frames, ew, eh, worst);
    assert(frames >= (background ? 8 : 15) && !late);
    assert(strcmp(name, "clip-phone270.mp4") ? rms > 1000 : rms == 0); // a tone, or silence for a clip without sound
    free(nv12);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "tests/data";
    setvbuf(stdout, NULL, _IOLBF, 0);
    clock_states();
    resampler();
    demux(dir);
    vfile_init();
    int16_t *pcm;
    size_t n;
    assert(vn_other_decode((const uint8_t *)"OggS000000000000000000", 20, &pcm, &n) == 1); // a voice message: not ours
    if (!vdec_available()) {
        puts("video file: no FFmpeg here: player not run");
        return 0;
    }
    char path[300];
    snprintf(path, sizeof path, "%s/clip-hevc.mp4", dir);
    uint8_t *f = slurp(path, &n);
    size_t len = n;
    assert(vn_other_decode(f, len, &pcm, &n) == -1); // named in the log, not played
    free(f);
    play(dir, "clip-landscape.mp4", 320, 180, 0);
    play(dir, "clip-phone90.mp4", 180, 320, 0); // the track matrix turns it
    play(dir, "clip-phone270.mp4", 180, 320, 0);
    play(dir, "clip-landscape.mp4", 320, 180, 1);
    puts("video file: all passed");
    return 0;
}
