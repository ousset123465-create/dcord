// SPDX-License-Identifier: AGPL-3.0-or-later
// Host check: audio of a 12-speaker call survives video receive (ovl19 hardware regression).
//
// On the console, audio dropped only while a camera was being decrypted: "open failed 290" of
// "rx 320" in the 5 s line. The video thread decrypted the camera's frames with the sender's AUDIO
// decryptor. A libdave decryptor keeps one nonce window per key; when the sender's video nonces
// run ahead of their audio nonces (separate counters per media, or a mostly quiet speaker with
// the camera on), the window passes the audio nonces and every audio frame is refused.
//
// Real libdave (two-member MLS group), the engine's own packet code (vau_build_packet,
// vau_open_packet), Opus, FIFO and mixer. 12 speakers, 4 with a camera (VRX_MAX), video frames
// decrypted 60 ms after their audio (reassembly). Two sender models, since which one Discord's
// clients use is not visible from here:
//   A  one encryptor per sender for audio and video (one nonce counter)
//   B  one encryptor per media (an audio counter and a video counter)
// and two receivers: "shared" (ovl19: video on the audio decryptor) and "split" (the fix).
// Then a real-time phase: a video thread decrypting 4 cameras (300 KB keyframes) under the
// engine's mutex while 12 speakers are opened, decoded and mixed every 20 ms tick; every tick
// must deliver all 12 frames within its budget.
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <dave/dave.h>
#include <opus.h>

#include "dave/external_sender_wrapper.h"
#include "voice_audio.h"

static unsigned checks, failures;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(c)) {                                                                                \
            failures++;                                                                            \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                  \
        }                                                                                          \
    } while (0)

void log_printf(const char *fmt, ...) { (void)fmt; }
void voice_set_system_mute(int muted) { (void)muted; }
unsigned voice_call_id(void) { return 0; }
void notify_call_audio(void) {}
int overlay_reload(void) { return -1; }
const char *overlay_state(void) { return "off"; }

#define SPEAKERS 12
#define CAMERAS 4 // VRX_MAX
#define ASSRC 1000u
#define VSSRC 2000u
#define TICKS 1000 // 20 s
#define VIDEO_LAG 3 // ticks between a video frame's last packet and its decrypt (reassembly)

// ---- the group (as tests/dave_video.c) -----------------------------------------------------
typedef struct {
    DAVEExternalSenderHandle ext;
    DAVESessionHandle a, b;
    DAVECommitResultHandle cr;
    DAVEWelcomeResultHandle wr;
} group;

static const char *user_a = "1234123412341234", *user_b = "5678567856785678";

static void on_failure(const char *source, const char *reason, void *user)
{
    (void)user;
    printf("  libdave reported (%s): %s\n", source, reason);
}

static int group_make(group *g)
{
    const uint64_t id = 1234567890123ull;
    const char *ids[] = {user_a, user_b};
    g->ext = daveExternalSenderCreate(id);
    g->a = daveSessionCreate(NULL, "", on_failure, NULL);
    g->b = daveSessionCreate(NULL, "", on_failure, NULL);
    if (!g->ext || !g->a || !g->b)
        return -1;
    uint8_t *eb = NULL;
    size_t el = 0;
    daveExternalSenderGetMarshalledExternalSender(g->ext, &eb, &el);
    daveSessionSetExternalSender(g->a, eb, el);
    daveSessionSetExternalSender(g->b, eb, el);
    daveFree(eb);
    daveSessionInit(g->a, 1, id, user_a);
    daveSessionInit(g->b, 1, id, user_b);
    uint8_t *kp = NULL, *prop = NULL, *cw = NULL, *commit = NULL, *welcome = NULL;
    size_t kpl = 0, pl = 0, cwl = 0, cl = 0, wl = 0;
    daveSessionGetMarshalledKeyPackage(g->b, &kp, &kpl);
    daveExternalSenderProposeAdd(g->ext, 0, kp, kpl, &prop, &pl);
    daveFree(kp);
    daveSessionProcessProposals(g->a, prop, pl, ids, 2, &cw, &cwl);
    daveFree(prop);
    daveExternalSenderSplitCommitWelcome(g->ext, cw, cwl, &commit, &cl, &welcome, &wl);
    daveFree(cw);
    g->cr = daveSessionProcessCommit(g->a, commit, cl);
    g->wr = daveSessionProcessWelcome(g->b, welcome, wl, ids, 2);
    daveFree(commit);
    daveFree(welcome);
    return g->cr && !daveCommitResultIsFailed(g->cr) && g->wr ? 0 : -1;
}

// Every simulated sender uses user_a's key: each has its own encryptor(s) and the receiver its
// own decryptor(s), so the nonce windows behave as with 12 distinct keys.
static DAVEEncryptorHandle sender_encryptor(group *g, uint32_t assrc, uint32_t vssrc)
{
    DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(g->a, user_a);
    DAVEEncryptorHandle e = daveEncryptorCreate();
    if (assrc)
        daveEncryptorAssignSsrcToCodec(e, assrc, DAVE_CODEC_OPUS);
    if (vssrc) // full-frame (no codec-specific clear ranges): the nonce use is what is tested
        daveEncryptorAssignSsrcToCodec(e, vssrc, DAVE_CODEC_OPUS);
    daveEncryptorSetPassthroughMode(e, false);
    daveEncryptorSetKeyRatchet(e, r);
    daveKeyRatchetDestroy(r);
    return e;
}

static DAVEDecryptorHandle receiver_decryptor(group *g)
{
    DAVEKeyRatchetHandle r = daveSessionGetKeyRatchet(g->b, user_a);
    DAVEDecryptorHandle d = daveDecryptorCreate();
    daveDecryptorTransitionToPassthroughMode(d, false);
    daveDecryptorTransitionToKeyRatchet(d, r);
    daveKeyRatchetDestroy(r);
    return d;
}

static const uint8_t transport_key[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                                          17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};

static void tone(int16_t *mono, int speaker, unsigned tick)
{
    for (int i = 0; i < VAU_FRAME; i++)
        mono[i] = (int16_t)(6000 * sin(2 * M_PI * (200 + 40 * speaker) * (tick * VAU_FRAME + i) / 48000.0));
}

static int video_due(unsigned tick) // 30 fps on a 50 Hz tick
{
    return (tick + 1) * 30 / 50 != tick * 30 / 50;
}

// A camera speaker talks 2 s of every 6 (the mostly quiet webcam user); the rest talk always.
static int talking(int s, unsigned tick)
{
    return s >= CAMERAS || ((tick / 100) + (unsigned)s) % 3 == 0;
}

typedef struct {
    unsigned audio_frames, audio_refused, audio_underruns, video_frames, video_refused;
} result;

typedef struct {
    int due, speaker;
    size_t n;
    uint8_t b[1400];
} vframe;

// ---- part 1: deterministic, both sender models x both receivers ----------------------------
static result run(group *g, int separate_counters, int split_decryptors)
{
    result res = {0};
    DAVEEncryptorHandle enc_a[SPEAKERS], enc_v[SPEAKERS];
    DAVEDecryptorHandle dec_a[SPEAKERS], dec_v[SPEAKERS];
    OpusEncoder *oe[SPEAKERS];
    OpusDecoder *od[SPEAKERS];
    static vau_fifo fifo[SPEAKERS];
    memset(fifo, 0, sizeof fifo);
    for (int s = 0; s < SPEAKERS; s++) {
        const int cam = s < CAMERAS;
        enc_a[s] = sender_encryptor(g, ASSRC + s, cam && !separate_counters ? VSSRC + s : 0);
        enc_v[s] = cam && separate_counters ? sender_encryptor(g, 0, VSSRC + s) : NULL;
        dec_a[s] = receiver_decryptor(g);
        dec_v[s] = cam && split_decryptors ? receiver_decryptor(g) : NULL;
        oe[s] = vau_encoder_new();
        od[s] = vau_decoder_new();
    }
    static vframe vq[TICKS * CAMERAS];
    unsigned vq_n = 0, vq_next = 0;
    uint32_t counter = 1;
    int primed_gap[SPEAKERS] = {0};
    for (unsigned t = 0; t < TICKS; t++) {
        // senders
        uint8_t pkts[SPEAKERS][VAU_MAX_PKT];
        size_t plen[SPEAKERS] = {0};
        for (int s = 0; s < SPEAKERS; s++) {
            if (talking(s, t)) {
                int16_t mono[VAU_FRAME];
                uint8_t opus[400];
                tone(mono, s, t);
                int n = opus_encode(oe[s], mono, VAU_FRAME, opus, sizeof opus);
                plen[s] = n > 0 ? vau_build_packet(enc_a[s], transport_key, ASSRC + s, (uint16_t)t, t * VAU_FRAME,
                                                   counter++, opus, (size_t)n, pkts[s], sizeof pkts[s])
                                : 0;
                CHECK(plen[s] > 0);
            }
            if (s < CAMERAS && video_due(t)) {
                uint8_t plain[1200];
                for (size_t i = 0; i < sizeof plain; i++)
                    plain[i] = (uint8_t)(1 + (i * 7 + t) % 251);
                vframe *f = &vq[vq_n];
                DAVEEncryptorHandle e = separate_counters ? enc_v[s] : enc_a[s];
                size_t got = 0;
                int rc = daveEncryptorEncrypt(e, DAVE_MEDIA_TYPE_VIDEO, VSSRC + s, plain, sizeof plain, f->b,
                                              sizeof f->b, &got);
                CHECK(rc == DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS);
                f->n = got;
                f->due = (int)t + VIDEO_LAG;
                f->speaker = s;
                vq_n++;
            }
        }
        // receiver tick: audio first, in arrival order (rx), then the video units now complete
        for (int s = 0; s < SPEAKERS; s++) {
            if (!plen[s])
                continue;
            res.audio_frames++;
            uint8_t opus[VAU_MAX_PKT];
            int16_t pcm[2 * VAU_FRAME];
            size_t m = vau_open_packet(dec_a[s], transport_key, pkts[s], plen[s], opus, sizeof opus, NULL);
            if (!m || opus_decode(od[s], opus, (opus_int32)m, pcm, VAU_FRAME, 0) != VAU_FRAME) {
                res.audio_refused++;
                continue;
            }
            vau_fifo_push(&fifo[s], pcm);
        }
        while (vq_next < vq_n && vq[vq_next].due <= (int)t) {
            vframe *f = &vq[vq_next++];
            uint8_t out[1400];
            size_t got = 0;
            DAVEDecryptorHandle d = split_decryptors ? dec_v[f->speaker] : dec_a[f->speaker];
            res.video_frames++;
            if (daveDecryptorDecrypt(d, DAVE_MEDIA_TYPE_VIDEO, f->b, f->n, out, sizeof out, &got) !=
                DAVE_DECRYPTOR_RESULT_CODE_SUCCESS)
                res.video_refused++;
        }
        // mixer: a talking speaker whose primed FIFO ran dry is an audible gap
        int32_t acc[2 * VAU_FRAME] = {0};
        int16_t f[2 * VAU_FRAME], out[2 * VAU_FRAME];
        for (int s = 0; s < SPEAKERS; s++) {
            const int was_primed = fifo[s].primed;
            if (vau_fifo_pop(&fifo[s], f))
                vau_mix_add(acc, f);
            else if (was_primed && talking(s, t) && t > 0 && talking(s, t - 1))
                primed_gap[s]++;
        }
        vau_mix_out(acc, out);
    }
    for (int s = 0; s < SPEAKERS; s++) {
        res.audio_underruns += (unsigned)primed_gap[s];
        daveEncryptorDestroy(enc_a[s]);
        if (enc_v[s])
            daveEncryptorDestroy(enc_v[s]);
        daveDecryptorDestroy(dec_a[s]);
        if (dec_v[s])
            daveDecryptorDestroy(dec_v[s]);
        opus_encoder_destroy(oe[s]);
        opus_decoder_destroy(od[s]);
    }
    return res;
}

// ---- part 2: real time, a video thread under the engine's mutex ------------------------------
#define RT_TICKS 250 // 5 s
#define KEYFRAME (300 * 1024)
#define PFRAME (20 * 1024)

static pthread_mutex_t engine_mu = PTHREAD_MUTEX_INITIALIZER; // the engine's mu
static volatile int rt_stop;
static group *rt_group; // the receiver session: only the video thread reads it during the run
static uint8_t *rt_vframes[CAMERAS][2]; // [key, P] ciphertext per camera
static size_t rt_vlen[CAMERAS][2];
static unsigned rt_video_ok, rt_video_bad;

static void *video_thread(void *arg)
{
    (void)arg;
    uint8_t *out = malloc(KEYFRAME + 1024);
    unsigned n = 0;
    while (!rt_stop) {
        for (int c = 0; c < CAMERAS && !rt_stop; c++) {
            const int k = n % 60 == 0; // a keyframe every 2 s per camera
            size_t got = 0;
            // The same unit again would be a replay, refused before any AES work: a fresh decryptor
            // (made outside the lock) keeps every pass a full decrypt.
            DAVEDecryptorHandle d = receiver_decryptor(rt_group);
            // video_frame holds mu through the decrypt (peer_free may destroy the decryptor)
            pthread_mutex_lock(&engine_mu);
            int rc = daveDecryptorDecrypt(d, DAVE_MEDIA_TYPE_VIDEO, rt_vframes[c][k ? 0 : 1],
                                          rt_vlen[c][k ? 0 : 1], out, KEYFRAME + 1024, &got);
            pthread_mutex_unlock(&engine_mu);
            daveDecryptorDestroy(d);
            if (rc == DAVE_DECRYPTOR_RESULT_CODE_SUCCESS)
                rt_video_ok++;
            else
                rt_video_bad++;
        }
        n++;
        usleep(33000 / 2); // twice the camera rate: worse than real
    }
    free(out);
    return NULL;
}

static int64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static void realtime(group *g)
{
    DAVEEncryptorHandle enc[SPEAKERS];
    DAVEDecryptorHandle dec[SPEAKERS];
    OpusEncoder *oe[SPEAKERS];
    OpusDecoder *od[SPEAKERS];
    static vau_fifo fifo[SPEAKERS];
    memset(fifo, 0, sizeof fifo);
    for (int s = 0; s < SPEAKERS; s++) {
        enc[s] = sender_encryptor(g, ASSRC + s, 0);
        dec[s] = receiver_decryptor(g);
        oe[s] = vau_encoder_new();
        od[s] = vau_decoder_new();
    }
    // the cameras' units (encrypted once; each camera's decryptor is its own, as the fix)
    uint8_t *plain = malloc(KEYFRAME);
    for (size_t i = 0; i < KEYFRAME; i++)
        plain[i] = (uint8_t)(1 + i % 251);
    for (int c = 0; c < CAMERAS; c++) {
        DAVEEncryptorHandle ve = sender_encryptor(g, 0, VSSRC + c);
        for (int k = 0; k < 2; k++) {
            size_t len = k == 0 ? KEYFRAME : PFRAME;
            rt_vframes[c][k] = malloc(len + 1024);
            daveEncryptorEncrypt(ve, DAVE_MEDIA_TYPE_VIDEO, VSSRC + c, plain, len, rt_vframes[c][k], len + 1024,
                                 &rt_vlen[c][k]);
        }
        daveEncryptorDestroy(ve);
    }
    free(plain);
    // pre-encode the audio (the sender is not the receiver's CPU)
    static uint8_t pk[RT_TICKS][SPEAKERS][VAU_MAX_PKT];
    static size_t pl[RT_TICKS][SPEAKERS];
    uint32_t counter = 1;
    for (unsigned t = 0; t < RT_TICKS; t++)
        for (int s = 0; s < SPEAKERS; s++) {
            int16_t mono[VAU_FRAME];
            uint8_t opus[400];
            tone(mono, s, t);
            int n = opus_encode(oe[s], mono, VAU_FRAME, opus, sizeof opus);
            pl[t][s] = vau_build_packet(enc[s], transport_key, ASSRC + s, (uint16_t)t, t * VAU_FRAME, counter++,
                                        opus, (size_t)n, pk[t][s], sizeof pk[t][s]);
        }
    pthread_t th;
    rt_group = g;
    rt_stop = 0;
    pthread_create(&th, NULL, video_thread, NULL);
    unsigned delivered = 0, refused = 0, short_ticks = 0, late = 0;
    int64_t worst_us = 0, worst_wait_us = 0, total_us = 0;
    int64_t next = now_us();
    for (unsigned t = 0; t < RT_TICKS; t++) {
        next += 20000;
        int64_t left = next - now_us();
        if (left > 0)
            usleep((useconds_t)left);
        const int64_t start = now_us();
        pthread_mutex_lock(&engine_mu);
        const int64_t got_lock = now_us();
        // rx: open + decode every speaker's frame; play: pop and mix one frame each
        for (int s = 0; s < SPEAKERS; s++) {
            uint8_t opus[VAU_MAX_PKT];
            int16_t pcm[2 * VAU_FRAME];
            size_t m = vau_open_packet(dec[s], transport_key, pk[t][s], pl[t][s], opus, sizeof opus, NULL);
            if (!m || opus_decode(od[s], opus, (opus_int32)m, pcm, VAU_FRAME, 0) != VAU_FRAME) {
                refused++;
                continue;
            }
            vau_fifo_push(&fifo[s], pcm);
        }
        int32_t acc[2 * VAU_FRAME] = {0};
        int16_t f[2 * VAU_FRAME], out[2 * VAU_FRAME];
        unsigned mixed = 0;
        for (int s = 0; s < SPEAKERS; s++)
            if (vau_fifo_pop(&fifo[s], f)) {
                vau_mix_add(acc, f);
                mixed++;
            }
        vau_mix_out(acc, out);
        pthread_mutex_unlock(&engine_mu);
        const int64_t end = now_us();
        delivered += mixed;
        if (t >= 1 && mixed != SPEAKERS) // tick 0 primes the FIFOs (two frames)
            short_ticks++;
        const int64_t work = end - start;
        total_us += work;
        if (work > worst_us)
            worst_us = work;
        if (got_lock - start > worst_wait_us)
            worst_wait_us = got_lock - start;
        if (end > next + 20000)
            late++;
    }
    rt_stop = 1;
    pthread_join(th, NULL);
    printf("  real time: %u ticks x %d speakers, video thread %u units decrypted (%u refused)\n",
           RT_TICKS, SPEAKERS, rt_video_ok, rt_video_bad);
    printf("  real time: delivered %u frames (expected %u), refused %u, short ticks %u, late ticks %u\n", delivered,
           (RT_TICKS - 1) * SPEAKERS, refused, short_ticks, late);
    printf("  real time: tick work avg %.2f ms, worst %.2f ms (lock wait worst %.2f ms), budget 20 ms\n",
           total_us / 1000.0 / RT_TICKS, worst_us / 1000.0, worst_wait_us / 1000.0);
    CHECK(refused == 0);
    CHECK(short_ticks == 0);
    CHECK(delivered >= (RT_TICKS - 1) * SPEAKERS);
    CHECK(worst_us < 20000);
    CHECK(late == 0);
    CHECK(rt_video_ok > 0 && rt_video_bad == 0);
    for (int s = 0; s < SPEAKERS; s++) {
        daveEncryptorDestroy(enc[s]);
        daveDecryptorDestroy(dec[s]);
        opus_encoder_destroy(oe[s]);
        opus_decoder_destroy(od[s]);
    }
    for (int c = 0; c < CAMERAS; c++) {
        free(rt_vframes[c][0]);
        free(rt_vframes[c][1]);
    }
}

static void show(const char *name, result r)
{
    printf("  %-44s audio %5u refused %4u underruns %3u | video %4u refused %4u\n", name, r.audio_frames,
           r.audio_refused, r.audio_underruns, r.video_frames, r.video_refused);
}

int main(void)
{
    group g = {0};
    if (group_make(&g) != 0) {
        printf("dave-av-split-test: no MLS group\n");
        return 1;
    }
    printf("dave-av-split-test: %d speakers, %d cameras, %d s, video decrypted %d ms after its audio\n", SPEAKERS,
           CAMERAS, TICKS / 50, VIDEO_LAG * 20);
    result a_shared = run(&g, 0, 0), a_split = run(&g, 0, 1);
    result b_shared = run(&g, 1, 0), b_split = run(&g, 1, 1);
    show("A one counter,   shared decryptor (ovl19)", a_shared);
    show("A one counter,   split decryptors (fix)", a_split);
    show("B media counters, shared decryptor (ovl19)", b_shared);
    show("B media counters, split decryptors (fix)", b_split);
    // the fix: no audio frame refused and no gap, with either sender model; video intact too
    CHECK(a_split.audio_refused == 0 && a_split.audio_underruns == 0 && a_split.video_refused == 0);
    CHECK(b_split.audio_refused == 0 && b_split.audio_underruns == 0 && b_split.video_refused == 0);
    // the hardware failure reproduced: the shared window refuses a camera speaker's audio
    CHECK(b_shared.audio_refused > 0);
    realtime(&g);
    printf("dave-av-split-test: %u checks, %u failed\n", checks, failures);
    return failures ? 1 : 0;
}
