// SPDX-License-Identifier: AGPL-3.0-or-later
// Posted videos (video_file.h). Compiled into stream.c (#include "video_file.c"): do not also list
// it in APP_SRC. Every name starts with vfile_ or vf_.
#include "video_file.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "video_frame.h"
#include "video_mp4.h"
#include "video_policy.h"
#include "voice_note.h"
#include "voice_video.h"

static pthread_mutex_t vf_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    vfile_clock clock;
    uint8_t *file; // owned; the decode thread reads it while running
    size_t len;
    mp4_file mp4;
    int running;   // the decode thread lives
    int stop;      // it should end now (another video was loaded)
} vf;              // vf_mu
static vdec_ring vf_ring; // its own lock, never freed

static int64_t vf_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void vf_free_locked(void)
{
    mp4_close(&vf.mp4);
    free(vf.file);
    vf.file = NULL;
    vf.len = 0;
}

// Waits until the held picture is due (200 ms at most) and puts it in the ring. 1 when shown.
static int vf_show(vdec *d, vdec_picture *pic)
{
    for (int k = 0; k < 40; k++) {
        pthread_mutex_lock(&vf_mu);
        const int64_t t = vfile_clock_at(&vf.clock, vf_now());
        const int end = vf.stop;
        pthread_mutex_unlock(&vf_mu);
        if (end || t < 0 || t * 1000 >= pic->pts)
            break;
        usleep(5000);
    }
    uint8_t *buf = vdec_ring_begin(&vf_ring, pic->size);
    if (!buf)
        return 0;
    if (vdec_output(d, buf, pic->size) != 0) {
        vdec_ring_abandon(&vf_ring);
        return 0;
    }
    pic->keyframe = VFRAME_PIC(pic->keyframe, vf.mp4.orient);
    vdec_ring_publish(&vf_ring, pic, vf_now());
    return 1;
}

static void *vf_main(void *arg)
{
    (void)arg;
    vdec *d = NULL;
    uint8_t *au = NULL;
    size_t cap = 0;
    unsigned i = 0, shown = 0, skips = 0, refused = 0;
    int seek = 1;
    for (;;) {
        const int64_t now = vf_now();
        pthread_mutex_lock(&vf_mu);
        const int64_t at_ms = vfile_clock_at(&vf.clock, now);
        const int watched = vfile_clock_watched(&vf.clock, now) && vau_video_mode() != VMODE_OFF, stop = vf.stop;
        pthread_mutex_unlock(&vf_mu);
        if (stop || at_ms < 0)
            break;
        const int64_t at = at_ms * 1000;
        if (!watched) { // the app is off the screen: no decoding; the clock goes on with the sound
            vdec_close(d);
            d = NULL;
            seek = 1;
            usleep(50000);
            continue;
        }
        const mp4_track *v = &vf.mp4.video; // stays until this thread ends (vfile_take waits for it)
        if (seek || (i < v->n && v->s[i].dts_us < at - VFILE_BEHIND_US)) {
            const unsigned key = mp4_key_before(v, at);
            if (seek || key > i) {
                if (!seek && d)
                    vdec_resync(d, "behind: skipping to a keyframe");
                skips += !seek;
                i = key;
            }
            seek = 0;
        }
        vdec_picture pic;
        if (i >= v->n && d && vdec_flush(d, &pic) == VDEC_FRAME) { // the pictures it still holds back
            shown += (unsigned)vf_show(d, &pic);
            continue;
        }
        if (i >= v->n || v->s[i].dts_us > at + 100000) { // everything decoded, or 100 ms ahead already
            usleep(5000);
            continue;
        }
        if (!d && !(d = vdec_open(2))) {
            if (!refused++)
                LOG("video file: no decoder (%s)", vdec_available() ? "every decoder is in use" : "not in this build");
            usleep(500000);
            seek = 1;
            continue;
        }
        const size_t n = mp4_access_unit(&vf.mp4, vf.file, i, &au, &cap);
        const int r = n ? vdec_decode(d, au, n, v->s[i].pts_us, &pic) : VDEC_ERROR;
        i++;
        if (r != VDEC_FRAME)
            continue;
        if (vf_show(d, &pic) && !shown++)
            LOG("video file: first picture %ux%u, turn %d", pic.width, pic.height, vorient_degrees(vf.mp4.orient));
    }
    vdec_stats st;
    vdec_get_stats(d, &st);
    vdec_close(d);
    free(au);
    pthread_mutex_lock(&vf_mu);
    LOG("video file: %s, %u pictures shown, %u decode errors, %u skips%s%s", vf.stop ? "stopped" : "ended", shown,
        st.errors, skips, st.last_error[0] ? ", last error: " : "", st.last_error);
    if (!vf.stop)
        vf_free_locked();
    vf.running = 0;
    pthread_mutex_unlock(&vf_mu);
    return NULL;
}

static int vf_latest(const char *user, uint64_t after, uint8_t *nv12, size_t cap, vdec_ring_info *info)
{
    if (strcmp(user, VFILE_USER) != 0)
        return -2;
    pthread_mutex_lock(&vf_mu);
    if (vfile_clock_ask(&vf.clock, vf_now()) && vf.mp4.video.supported) {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 512 * 1024);
        pthread_t th;
        vf.stop = 0;
        vf.running = pthread_create(&th, &attr, vf_main, NULL) == 0;
        pthread_attr_destroy(&attr);
        LOG("video file: playing%s", vf.running ? "" : ": no thread");
    }
    pthread_mutex_unlock(&vf_mu);
    return vdec_ring_read(&vf_ring, 0, after, nv12, cap, info);
}

static int vf_decoding(const char *user)
{
    if (strcmp(user, VFILE_USER) != 0)
        return 0;
    pthread_mutex_lock(&vf_mu);
    vfile_clock_at(&vf.clock, vf_now());
    const int on = vf.clock.state == VFILE_READY || vf.clock.state == VFILE_PLAYING;
    pthread_mutex_unlock(&vf_mu);
    return on;
}

// ---- the sound track ----
typedef struct {
    const uint8_t *file;
    const mp4_track *t;
    unsigned i;
} vf_packets;

static int vf_next_packet(void *user, const uint8_t **p, size_t *n)
{
    vf_packets *a = user;
    if (a->i >= a->t->n)
        return 0;
    *p = a->file + a->t->s[a->i].off;
    *n = a->t->s[a->i].size;
    a->i++;
    return 1;
}

// vn_other_decode (voice_note.h): 1 not an MP4, 0 decoded (and kept for its pictures), -1 refused.
static int vfile_take(const uint8_t *file, size_t len, int16_t **pcm, size_t *n)
{
    if (!mp4_is(file, len))
        return 1;
    uint8_t *copy_ = malloc(len); // the caller frees its own after the reply
    mp4_file m;
    if (!copy_)
        return -1;
    memcpy(copy_, file, len);
    if (mp4_open(copy_, len, &m) != 0) {
        LOG("video file: %zu bytes, no readable tracks (fragmented, or not an MP4)", len);
        free(copy_);
        return -1;
    }
    int64_t dur = m.video.duration_us > m.audio.duration_us ? m.video.duration_us : m.audio.duration_us;
    LOG("video file: %zu bytes, video %s %ux%u %u samples%s turn %d, sound %s %u Hz %u ch%s, %.1f s", len,
        m.video.fourcc[0] ? m.video.fourcc : "none", m.width, m.height, m.video.n, m.video.supported ? "" : " (NOT DECODABLE)",
        vorient_degrees(m.orient), m.audio.fourcc[0] ? m.audio.fourcc : "none", m.rate, m.channels,
        m.audio.n && !m.audio.supported ? " (NOT DECODABLE)" : "", (double)dur / 1e6);
    if (dur > (int64_t)VFILE_MAX_SECONDS * 1000000)
        dur = (int64_t)VFILE_MAX_SECONDS * 1000000;
    const int decodable = vdec_available() && ((m.video.supported && m.video.n) || (m.audio.supported && m.audio.n));
    const size_t want = dur > 0 ? (size_t)(dur * 48 / 1000) : 0;
    int16_t *out = decodable && want ? calloc(want, sizeof *out) : NULL; // silence where there is no sound
    if (!out) {
        LOG("video file: refused (%s)", decodable ? "no length or no memory" : "nothing in it this build decodes");
        mp4_close(&m);
        free(copy_);
        return -1;
    }
    if (m.audio.supported && m.audio.n) {
        vf_packets a = {copy_, &m.audio, 0};
        float *mono = NULL;
        size_t got = 0;
        unsigned rate = 0;
        if (vdec_aac_decode(m.asc, m.asc_len, vf_next_packet, &a, VFILE_MAX_SECONDS, &mono, &got, &rate) == 0) {
            // The edit list cuts the encoder's priming: samples before 0 are not heard.
            const int64_t first = m.audio.s[0].pts_us;
            const size_t cut = first < 0 ? (size_t)(-first * (int64_t)rate / 1000000) : 0;
            if (cut < got)
                vfile_to_48k(mono + cut, got - cut, rate, out, want);
        } else {
            LOG("video file: the sound does not decode: playing the picture alone");
        }
        free(mono);
    }
    pthread_mutex_lock(&vf_mu);
    vf.stop = 1;
    for (int i = 0; vf.running && i < 400; i++) { // the decode thread leaves the old file first
        pthread_mutex_unlock(&vf_mu);
        usleep(10000);
        pthread_mutex_lock(&vf_mu);
    }
    if (vf.running) { // stuck in one decode for 4 s: keep its file, refuse this one
        pthread_mutex_unlock(&vf_mu);
        LOG("video file: the last video is still closing");
        mp4_close(&m);
        free(copy_);
        free(out);
        return -1;
    }
    vf_free_locked();
    vf.file = copy_;
    vf.len = len;
    vf.mp4 = m;
    vf.stop = 0;
    vfile_clock_load(&vf.clock, dur / 1000);
    vdec_ring_reset(&vf_ring, 1); // the last video's picture is not this one's
    pthread_mutex_unlock(&vf_mu);
    *pcm = out;
    *n = want;
    return 0;
}

void vfile_init(void)
{
    static const vau_video_source source = {vf_latest, vf_decoding};
    vdec_ring_init(&vf_ring);
    vau_video_set_source(&source);
    vn_other_decode = vfile_take;
}
