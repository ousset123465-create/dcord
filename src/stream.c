// SPDX-License-Identifier: AGPL-3.0-or-later
// Go Live (stream.h, docs/go-live.md). Two halves meet in `conn`:
//   - the stream thread runs the stream's voice websocket: identify, UDP setup, the
//     transport key and the DAVE group (group id rtc_server_id - 1), and asks the
//     console for a keyframe every second;
//   - the broadcast's frames arrive on Remote Play's threads and go out from there:
//     DAVE-encrypt the whole frame, then RTP (H.264 FU-A at 90 kHz, Opus at 48 kHz),
//     then the transport seal with one nonce counter for both.
// Everything in conn that both halves touch is guarded by mlock.
// ponytail: no resume; a dropped stream connection ends the broadcast with an error.
//
// The other direction, watching someone's Go Live, uses the same connection code with conn.watch
// set: the same identify, UDP setup and DAVE group, but nothing is sent except heartbeats and
// keyframe requests; a thread hands the received datagrams to the video engine (voice_video.h
// vau_stream_*). stream_watch.h decides when.
#include "stream.h"
#include "json_num.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <dave/dave.h>
#include "broadcast.h"
#include "capture_proto.h"
#include "dave_fail.h"
#include "log.h"
#include "stream_watch.h"
#include "tls.h"
#include "video_policy.h"
#include "video_file.h"
#include "voice.h"
#include "voice_proto.h"
#include "voice_video.h"
#include "ws.h"

#define IDS 32
#define MAX_USERS 99 // a call's limit (voice.c)
#define PT_OPUS 120
#define PT_H264 101
#define PT_H264_RTX 102
#define RTP_MTU VOICE_VIDEO_MTU // largest NAL or FU-A fragment data
// The playout-delay header extension the reference clients put on video: with it Discord's
// stream server drops every video packet (2026-10-28, error 2012 on viewers).
#define VIDEO_EXT 0

typedef struct {
    unsigned gen; // the stream_start it serves (see gen below), or the watch (watch_gen)
    int watch;    // receiving `streamer`'s Go Live, not sending ours
    char streamer[IDS];
    voice_video_user seen; // the streamer's op 12, which may come before the session (op 4)
    pthread_t rx;
    int rx_started;
    _Atomic int rx_stop;
    char endpoint[256], token[256], server_id[IDS], user_id[IDS], session_id[64];
    ws_conn ws;
    int udp;
    uint32_t audio_ssrc, video_ssrc, rtx_ssrc;
    uint8_t key[32];
    int64_t seq_ack, hb_ms, next_hb, hb_sent;
    int hb_acked, healthy, announced;
    int dave_version, pending_version, dave_ready;
    int readds; // op 31 re-add requests in a row
    DAVESessionHandle dave;
    DAVEEncryptorHandle enc;
    uint8_t ext_sender[512];
    size_t ext_sender_len;
    char users[MAX_USERS][IDS];
    int n_users;
    // the media half (mlock)
    int media_ok, need_idr; // need_idr: viewers start from a keyframe, so P-frames wait
    uint16_t seq_a, seq_v, seq_rtx;
    uint32_t ts_a, counter;
    _Atomic int spent; // the 32-bit GCM nonce is nearly used up: the stream must end
    int64_t t0;
    unsigned sent_frames, sent_packets, sent_audio, dropped;
    uint64_t video_bytes; // encoded video since the last 5 s line (the encoder's real rate)
    voice_rtx_cache rtx;
    _Atomic int key_wanted;             // a viewer or on_video needs a keyframe; stays until key_due asks for it
    int64_t next_key, last_asked;       // key_due (serve's thread): the next periodic one, the last wanted one
    unsigned gaps_seen, gap_longest_ms; // frames that came after a gap of GAP_MS or more, per 5 s
    int64_t rtx_window_ms;
    unsigned rtx_window_video, rtx_window_attempts;
    // Frame pacing diagnosis (capture_proto.h cap_gap_bucket): gaps between frames handed to
    // on_video, gaps between the RTP timestamps sent, the longest send (us), per 5 s
    unsigned in_gaps[CAP_GAP_BUCKETS], ts_gaps[CAP_GAP_BUCKETS];
    int64_t last_in_us, last_ts_us, longest_send_us;
    // What viewers report back (RTCP), read by serve() and logged every 5 s
    rtcp_stats rtcp_v;
    unsigned rtcp_in, rtcp_bad;
    unsigned rtx_sent, rtx_missed;
    char err[200];
} conn;

// Posted videos are compiled into this file, so the core needs no Makefile change (as voice_audio.c
// does with video_rtp.c); nothing here but vfile_init is used.
#include "video_file.c"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // the gateway side below
static pthread_mutex_t mlock = PTHREAD_MUTEX_INITIALIZER; // conn's shared part, DAVE
static char state[16] = "off", error[200];
static int want, running, viewers;
// This generation's STREAM_CREATE came. Until it does, a STREAM_DELETE for the same key is
// the previous stream's (stopped and started again at once), not this one's.
static int created;
// Each stream_start is a generation: a connection ending after Go Live was stopped and
// started again (same key) must not take the new stream down with it.
static unsigned gen;
static char guild[IDS], channel[IDS], self[IDS], session[64], key_[160];
static char rtc_server[IDS], endpoint[256], token[256];
static cJSON *gw_queue[12];
static int gw_count;
static conn *media; // the live connection, for the frame senders (mlock)
static uint8_t sps_pps[512];
static size_t sps_pps_len; // the latest parameter sets (mlock)

// Watching (lock). Every connection asked for is a generation; an older one makes way.
static stream_watch sw;
static unsigned watch_gen;
static int watch_open;         // the generation watch_gen wants its connection
static int watch_running;      // a watch connection's thread lives
static int watch_ticking;      // watch_main runs (only while someone looks, or something is open)
static char watch_session[64], watch_self[IDS];

static int64_t mono_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void copy(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", src ? src : "");
}

static const char *str(cJSON *o, const char *k)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static int64_t num(cJSON *o, const char *k)
{
    cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(v) ? (int64_t)v->valuedouble : cJSON_IsString(v) ? strtoll(v->valuestring, NULL, 10) : 0;
}

static void set_state(const char *s, const char *why)
{
    pthread_mutex_lock(&lock);
    copy(state, sizeof state, s);
    if (why)
        copy(error, sizeof error, why);
    pthread_mutex_unlock(&lock);
}

const char *stream_state(void)
{
    return state;
}

const char *stream_error(void)
{
    return error;
}

int stream_viewers(void)
{
    return viewers;
}

// lock held. Queues a gateway op for the gateway thread.
static void gw_push(int op, cJSON *d)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "op", op);
    cJSON_AddItemToObject(m, "d", d);
    if (gw_count < (int)(sizeof gw_queue / sizeof *gw_queue))
        gw_queue[gw_count++] = m;
    else {
        LOG("stream: gateway queue full, dropped op %d", op);
        cJSON_Delete(m);
    }
}

void stream_forget_gateway(void)
{
    pthread_mutex_lock(&lock);
    while (gw_count)
        cJSON_Delete(gw_queue[--gw_count]);
    pthread_mutex_unlock(&lock);
}

int stream_gateway_pending(void)
{
    pthread_mutex_lock(&lock);
    int n = gw_count;
    pthread_mutex_unlock(&lock);
    return n;
}

cJSON *stream_take_gateway(void)
{
    pthread_mutex_lock(&lock);
    cJSON *m = NULL;
    if (gw_count) {
        m = gw_queue[0];
        memmove(gw_queue, gw_queue + 1, (size_t)--gw_count * sizeof *gw_queue);
    }
    pthread_mutex_unlock(&lock);
    return m;
}

// ---- media: frames from the broadcast -------------------------------------------

// mlock held. RTX shares the nonce space with both original media streams.
static int send_packet(conn *c, const uint8_t *plain, size_t n)
{
    uint8_t out[12 + 8 + RTP_MTU + 2 + 32];
    if (c->counter >= 0xFFFF0000u) { // a 32-bit nonce must never repeat (about 24 days of stream)
        c->dropped++;
        c->spent = 1; // serve() ends the stream with a reason
        return 0;
    }
    size_t len = voice_gcm_seal(c->key, c->counter++, plain, n, out, sizeof out);
    // Never wait here: this is also Remote Play's video thread, and a full buffer is a lost packet.
    if (len && send(c->udp, out, len, MSG_DONTWAIT) == (ssize_t)len) {
        c->sent_packets++;
        return 1;
    }
    c->dropped++;
    return 0;
}

// mlock held. Independent of logging, so a delayed log cannot extend the RTX budget.
static void rtx_window(conn *c, int64_t now)
{
    if (now - c->rtx_window_ms >= 5000) {
        c->rtx_window_ms = now;
        c->rtx_window_video = c->rtx_window_attempts = 0;
    }
}

// mlock held. One RTP packet: header (+ the playout-delay extension on video), payload,
// sealed with the connection's transport key. Cache the payload after DAVE, before transport encryption.
static void send_rtp(conn *c, int pt, uint32_t ssrc, uint16_t seq, uint32_t ts, int marker, int ext,
                     const uint8_t *p, size_t n)
{
    uint8_t plain[12 + 8 + RTP_MTU + 2];
    size_t h = 12;
    if (n > sizeof plain - h - 8)
        return;
    plain[0] = ext ? 0x90 : 0x80;
    plain[1] = (uint8_t)(pt | (marker ? 0x80 : 0));
    plain[2] = (uint8_t)(seq >> 8), plain[3] = (uint8_t)seq;
    plain[4] = (uint8_t)(ts >> 24), plain[5] = (uint8_t)(ts >> 16), plain[6] = (uint8_t)(ts >> 8), plain[7] = (uint8_t)ts;
    plain[8] = (uint8_t)(ssrc >> 24), plain[9] = (uint8_t)(ssrc >> 16), plain[10] = (uint8_t)(ssrc >> 8),
    plain[11] = (uint8_t)ssrc;
    if (ext) { // one-byte header extension: ID 5 playout delay, min = max = 0
        static const uint8_t e[8] = {0xbe, 0xde, 0x00, 0x01, 0x52, 0x00, 0x00, 0x00};
        memcpy(plain + 12, e, 8);
        h += 8;
    }
    memcpy(plain + h, p, n);
    // Cached before the send: a packet the socket refused left a gap a NACK can still fill.
    if (pt == PT_H264)
        voice_rtx_store(&c->rtx, seq, ts, marker, p, n);
    if (send_packet(c, plain, h + n) && pt == PT_H264) {
        rtx_window(c, mono_ms());
        c->rtx_window_video++;
    }
}

// Pacing (2026-11-09): a keyframe is 120-450 KB, 100-370 packets, and was sent in one burst
// every second; viewers on a Wi-Fi console saw hiccups. Video now leaves in batches of
// PACE_BATCH packets at no more than PACE_BITS_PER_S, with mlock released between batches so
// sound keeps flowing. ponytail: fixed cap, the knob to tune if Wi-Fi still drops bursts.
#define KEY_EVERY_MS 3000 // a keyframe at least this often (and whenever a viewer asks)
#define KEY_ASK_MS 500    // and at most this often when asked: each one is several times a normal frame
#define GAP_MS 250        // no frame for this long: the picture stood still at the viewers (a game start's hitch is 170)
#define RTCP_POLL_MS 20   // how often viewers' reports are read; at 200 a lost packet could come back too late to show
#define PACE_BATCH 8
// 80 Mbit/s (was 40): a 200 KB keyframe at 40 took 45-68 ms, over a 33 ms frame period, and
// delayed the next frame (console 2026-11-10). At 80 it leaves in about 25 ms.
#define PACE_BITS_PER_S 80000000LL

struct video_out {
    conn *c;
    uint32_t ts;
    unsigned in_batch;
    int gone;         // the connection ended while mlock was released: send nothing more
    int64_t next_us;  // when the next batch may leave
};

static int64_t mono_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static void emit_video(void *user, const uint8_t *payload, size_t len, int marker)
{
    struct video_out *v = user;
    if (v->gone)
        return;
    if (v->in_batch == PACE_BATCH && bc_paced()) {
        v->in_batch = 0;
        conn *c = v->c;
        pthread_mutex_unlock(&mlock);
        const int64_t now = mono_us();
        if (v->next_us > now)
            usleep((useconds_t)(v->next_us - now));
        else
            v->next_us = now; // behind (or first batch): no catch-up burst
        v->next_us += PACE_BATCH * (RTP_MTU + 40) * 8 * 1000000LL / PACE_BITS_PER_S;
        pthread_mutex_lock(&mlock);
        if (media != c || !c->media_ok) { // compared, never dereferenced, once it may be gone
            v->gone = 1;
            return;
        }
    }
    v->in_batch++;
    send_rtp(v->c, PT_H264, v->c->video_ssrc, v->c->seq_v++, v->ts, marker, VIDEO_EXT, payload, len);
}

// mlock held (released and retaken between batches). RFC 6184 (h264_packetize): a NAL up to
// RTP_MTU whole, a larger one as FU-A. Returns 0 if the connection ended meanwhile: then c
// must not be touched.
static int send_frame_rtp(conn *c, const uint8_t *f, size_t n, uint32_t ts)
{
    static int64_t next_us; // shared across frames, so back-to-back frames keep the pace (mlock)
    // Start on a batch boundary so a frame's first packets keep the pace too.
    struct video_out v = {c, ts, bc_paced() ? PACE_BATCH : 0, 0, next_us};
    h264_packetize(f, n, RTP_MTU, emit_video, &v);
    next_us = v.next_us;
    return !v.gone;
}

// serve()'s thread only. No cached packet pointer survives the lock.
static void retransmit(conn *c, const uint16_t *nacks, size_t n)
{
    pthread_mutex_lock(&mlock);
    if (media == c && c->media_ok && c->rtx_ssrc) {
        const int64_t now = mono_ms();
        rtx_window(c, now);
        unsigned in_batch = 0;
        for (size_t i = 0; i < n; i++) {
            // Paced like the video itself (PACE_BATCH at PACE_BITS_PER_S), mlock released between
            // batches so sound and frames keep flowing; the conn may end meanwhile.
            if (in_batch == PACE_BATCH) {
                in_batch = 0;
                pthread_mutex_unlock(&mlock);
                usleep((useconds_t)(PACE_BATCH * (RTP_MTU + 40) * 8 * 1000000LL / PACE_BITS_PER_S));
                pthread_mutex_lock(&mlock);
                if (media != c || !c->media_ok)
                    break;
            }
            voice_rtx_packet *p = voice_rtx_find(&c->rtx, nacks[i]);
            if (!p) {
                c->rtx_missed++;
                continue;
            }
            if ((p->last_rtx_ms >= 0 && now - p->last_rtx_ms < 100) ||
                c->rtx_window_attempts >= c->rtx_window_video / 4)
                continue;
            uint8_t plain[14 + RTP_MTU + 2];
            size_t len = voice_rtx_build(p, PT_H264_RTX, c->rtx_ssrc, c->seq_rtx, plain, sizeof plain);
            if (!len)
                continue;
            c->seq_rtx++;
            p->last_rtx_ms = now;
            c->rtx_window_attempts++; // failed sends consume the budget too
            in_batch++;
            if (send_packet(c, plain, len))
                c->rtx_sent++;
        }
    }
    pthread_mutex_unlock(&mlock);
}

// serve()'s thread only. Discord's media server sends receiver reports, NACKs, PLIs and REMB
// to our UDP socket; nothing else reads it after IP discovery. Retransmits NACKs and returns
// whether a viewer asked for a keyframe (PLI or FIR) in what was read.
static int read_rtcp(conn *c)
{
    const unsigned asked = c->rtcp_v.pli + c->rtcp_v.fir;
    uint8_t in[1500], plain[1500];
    for (int i = 0; i < 64; i++) {
        ssize_t n = recv(c->udp, in, sizeof in, MSG_DONTWAIT);
        if (n <= 0)
            break;
        if (n < 8 || in[1] < 200 || in[1] > 206) // RTP or anything else: not a report
            continue;
        c->rtcp_in++;
        size_t m = voice_gcm_open_rtcp(c->key, in, (size_t)n, plain, sizeof plain);
        uint16_t nacks[RTCP_NACK_MAX];
        size_t n_nacks;
        if (!m || rtcp_parse_nacks(plain, m, c->video_ssrc, &c->rtcp_v, nacks, RTCP_NACK_MAX, &n_nacks))
            c->rtcp_bad++;
        else if (n_nacks)
            retransmit(c, nacks, n_nacks);
    }
    return c->rtcp_v.pli + c->rtcp_v.fir != asked;
}

static void on_video(const uint8_t *au, size_t n, int keyframe)
{
    (void)keyframe;
    const int64_t arrived_us = mono_us();
    // Which NAL types the access unit holds; AUDs (9) are left out of what is sent.
    int has_slice = 0, has_idr = 0, has_ps = 0;
    size_t pos = 0, len, nals = 0, payload = 0;
    const uint8_t *nal;
    while ((nal = h264_next_nal(au, n, &pos, &len)) && len) {
        int t = nal[0] & 0x1f;
        nals++;
        payload += len;
        has_slice |= t == 1 || t == 5;
        has_idr |= t == 5;
        has_ps |= t == 7 || t == 8;
    }
    pthread_mutex_lock(&mlock);
    if (has_ps && !has_slice) { // Remote Play sends SPS and PPS as a frame of their own
        if (n <= sizeof sps_pps) {
            memcpy(sps_pps, au, n);
            sps_pps_len = n;
        }
        pthread_mutex_unlock(&mlock);
        return;
    }
    conn *c = media;
    if (!c || !c->media_ok || !has_slice || (c->need_idr && !has_idr)) {
        if (c && c->media_ok && has_slice)
            c->key_wanted = 1; // held back for a keyframe: ask now, not at the next periodic one
        pthread_mutex_unlock(&mlock);
        return;
    }
    c->need_idr = 0;
    // Viewers who join late need SPS and PPS in front of every IDR.
    size_t extra = has_idr && !has_ps ? sps_pps_len : 0;
    // Rebuilt with 4-byte start codes; Remote Play puts 3-byte ones between slices.
    uint8_t *frame = malloc(extra + payload + 4 * nals);
    size_t m = 0;
    if (frame) {
        memcpy(frame, sps_pps, extra);
        m = extra;
        pos = 0;
        while ((nal = h264_next_nal(au, n, &pos, &len)) && len) {
            if ((nal[0] & 0x1f) == 9)
                continue;
            static const uint8_t sc[4] = {0, 0, 0, 1};
            memcpy(frame + m, sc, 4);
            memcpy(frame + m + 4, nal, len);
            m += 4 + len;
        }
    }
    uint8_t *out = NULL;
    size_t out_len = m;
    if (frame && c->dave_version > 0) {
        // libdave's estimate leaves 64 bytes for the trailer, but the trailer lists every
        // NAL's clear range (~4 bytes each) and Remote Play's IDRs carry ~25 slices.
        size_t cap = daveEncryptorGetMaxCiphertextByteSize(c->enc, DAVE_MEDIA_TYPE_VIDEO, m) + 8 * (nals + 2);
        out = malloc(cap);
        if (!out || daveEncryptorEncrypt(c->enc, DAVE_MEDIA_TYPE_VIDEO, c->video_ssrc, frame, m, out, cap,
                                         &out_len) != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS) {
            free(out);
            out = NULL;
            c->dropped++;
        }
    }
    const uint8_t *send_buf = c->dave_version > 0 ? out : frame;
    int w = 0, h = 0, fps = 0;
    bc_profile(&w, &h, &fps);
    const int64_t period = fps > 0 ? 1000000 / fps : 33333, stamp_us = mono_us();
    // Frames are back after a gap: the encoder may have dropped some, and a viewer may have given up on the old ones.
    const int64_t gap_ms = c->last_in_us ? (arrived_us - c->last_in_us) / 1000 : 0;
    if (gap_ms >= GAP_MS) {
        c->gaps_seen++;
        c->gap_longest_ms = gap_ms > c->gap_longest_ms ? (unsigned)gap_ms : c->gap_longest_ms;
    }
    if ((gap_ms >= GAP_MS && !has_idr) || !send_buf) // !send_buf: this frame is lost, the next ones build on it
        c->key_wanted = 1;
    if (c->last_in_us)
        c->in_gaps[cap_gap_bucket(arrived_us - c->last_in_us, period)]++;
    c->last_in_us = arrived_us;
    if (send_buf) {
        if (c->last_ts_us)
            c->ts_gaps[cap_gap_bucket(stamp_us - c->last_ts_us, period)]++;
        c->last_ts_us = stamp_us;
        if (send_frame_rtp(c, send_buf, out_len, (uint32_t)((mono_ms() - c->t0) * 90))) {
            c->sent_frames++;
            c->video_bytes += n;
            if (mono_us() - stamp_us > c->longest_send_us)
                c->longest_send_us = mono_us() - stamp_us;
        }
    }
    pthread_mutex_unlock(&mlock);
    free(frame);
    free(out);
}

static void on_audio(const uint8_t *opus, size_t n)
{
    pthread_mutex_lock(&mlock);
    conn *c = media;
    if (c && c->media_ok) {
        uint8_t body[1500];
        const uint8_t *p = opus;
        size_t m = n;
        if (c->dave_version > 0) {
            size_t cap = daveEncryptorGetMaxCiphertextByteSize(c->enc, DAVE_MEDIA_TYPE_AUDIO, n);
            if (cap > sizeof body || daveEncryptorEncrypt(c->enc, DAVE_MEDIA_TYPE_AUDIO, c->audio_ssrc, opus, n, body,
                                                          cap, &m) != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS)
                p = NULL;
            else
                p = body;
        }
        // The clock, not the count, so dropped frames do not pull the sound behind the picture;
        // never less than a frame on, so frames arriving together keep their order.
        const uint32_t clock = (uint32_t)((mono_ms() - c->t0) * 48);
        if ((int32_t)(clock - c->ts_a) > 0)
            c->ts_a = clock;
        if (p) {
            send_rtp(c, PT_OPUS, c->audio_ssrc, c->seq_a++, c->ts_a, 0, 0, p, m);
            c->sent_audio++;
        }
        c->ts_a += 480; // 10 ms at 48 kHz
    }
    pthread_mutex_unlock(&mlock);
}

static const bc_sink sink = {.video = on_video, .audio = on_audio};

static void watch_viewed(const char *streamer);

void stream_init(void)
{
    bc_set_sink(&sink);
    vau_stream_on_view(watch_viewed);
    vfile_init(); // posted videos (video_file.h)
}

// ---- the stream connection ------------------------------------------------------

static int send_text(conn *c, cJSON *m)
{
    char *s = cJSON_PrintUnformatted(m);
    cJSON_Delete(m);
    int r = s ? ws_send(&c->ws, WS_TEXT, s, strlen(s)) : -1;
    free(s);
    return r;
}

static int send_plain(conn *c, char *s)
{
    int r = s ? ws_send(&c->ws, WS_TEXT, s, strlen(s)) : -1;
    free(s);
    return r;
}

static cJSON *op(int n, cJSON **d)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "op", n);
    *d = cJSON_AddObjectToObject(m, "d");
    return m;
}

static int send_bin(conn *c, int code, const uint8_t *p, size_t n)
{
    uint8_t *buf = malloc(n + 1);
    if (!buf)
        return -1;
    size_t k = voice_bin_build(buf, n + 1, code, p, n);
    int r = k ? ws_send(&c->ws, WS_BINARY, buf, k) : -1;
    free(buf);
    return r;
}

static int identify(conn *c)
{
    cJSON *d, *m = op(0, &d);
    cJSON_AddStringToObject(d, "server_id", c->server_id);
    cJSON_AddStringToObject(d, "user_id", c->user_id);
    cJSON_AddStringToObject(d, "session_id", c->session_id);
    cJSON_AddStringToObject(d, "token", c->token);
    cJSON_AddTrueToObject(d, "video");
    cJSON *s = cJSON_CreateObject();
    cJSON_AddStringToObject(s, "type", "screen");
    cJSON_AddStringToObject(s, "rid", "100");
    cJSON_AddNumberToObject(s, "quality", 100);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(d, "streams"), s);
    cJSON_AddNumberToObject(d, "max_dave_protocol_version", daveMaxSupportedProtocolVersion());
    return send_text(c, m);
}

// Op 12: the video stream on (with its size) or off.
static int video_attributes(conn *c, int on)
{
    cJSON *d, *m = op(12, &d);
    cJSON_AddNumberToObject(d, "audio_ssrc", c->audio_ssrc);
    cJSON_AddNumberToObject(d, "video_ssrc", on ? c->video_ssrc : 0);
    cJSON_AddNumberToObject(d, "rtx_ssrc", on ? c->rtx_ssrc : 0);
    cJSON *streams = cJSON_AddArrayToObject(d, "streams");
    if (on) {
        cJSON *s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "type", "video");
        cJSON_AddStringToObject(s, "rid", "100");
        cJSON_AddNumberToObject(s, "ssrc", c->video_ssrc);
        cJSON_AddTrueToObject(s, "active");
        cJSON_AddNumberToObject(s, "quality", 100);
        cJSON_AddNumberToObject(s, "rtx_ssrc", c->rtx_ssrc);
        int w, h, fps;
        bc_profile(&w, &h, &fps);
        cJSON_AddNumberToObject(s, "max_bitrate", h >= 1080 ? 20000000 : 10000000);
        cJSON_AddNumberToObject(s, "max_framerate", fps);
        cJSON *r = cJSON_AddObjectToObject(s, "max_resolution");
        cJSON_AddStringToObject(r, "type", "fixed");
        cJSON_AddNumberToObject(r, "width", w);
        cJSON_AddNumberToObject(r, "height", h);
        cJSON_AddItemToArray(streams, s);
    }
    return send_text(c, m);
}

static int select_protocol(conn *c, const char *address, uint16_t port)
{
    cJSON *d, *m = op(1, &d);
    cJSON_AddStringToObject(d, "protocol", "udp");
    cJSON *data = cJSON_AddObjectToObject(d, "data");
    cJSON_AddStringToObject(data, "address", address);
    cJSON_AddNumberToObject(data, "port", port);
    cJSON_AddStringToObject(data, "mode", VOICE_MODE_GCM);
    cJSON *codecs = cJSON_AddArrayToObject(d, "codecs");
    cJSON *a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "name", "opus");
    cJSON_AddStringToObject(a, "type", "audio");
    cJSON_AddNumberToObject(a, "priority", 1000);
    cJSON_AddNumberToObject(a, "payload_type", PT_OPUS);
    cJSON_AddItemToArray(codecs, a);
    cJSON *v = cJSON_CreateObject();
    cJSON_AddStringToObject(v, "name", "H264");
    cJSON_AddStringToObject(v, "type", "video");
    cJSON_AddNumberToObject(v, "priority", 1000);
    cJSON_AddNumberToObject(v, "payload_type", PT_H264);
    cJSON_AddNumberToObject(v, "rtx_payload_type", PT_H264_RTX);
    cJSON_AddBoolToObject(v, "encode", !c->watch);
    cJSON_AddTrueToObject(v, "decode");
    cJSON_AddItemToArray(codecs, v);
    return send_text(c, m);
}

static int udp_open(conn *c, const char *ip, int port)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1)
        return -1;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    struct timeval tv = {.tv_sec = 1};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    int buf = 1 << 20; // a keyframe goes out as one burst of packets
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof buf);
    if (c->watch) { // and comes in as one
        buf = 2 << 20;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    }
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) {
        close(fd);
        return -1;
    }
    c->udp = fd;
    return 0;
}

static int discover(conn *c, char address[64], uint16_t *port)
{
    uint8_t req[74], rep[74];
    voice_ip_discovery_request(req, c->audio_ssrc);
    for (int i = 0; i < 5; i++) {
        if (send(c->udp, req, sizeof req, 0) != (ssize_t)sizeof req)
            return -1;
        ssize_t n = recv(c->udp, rep, sizeof rep, 0);
        if (n == (ssize_t)sizeof rep && voice_ip_discovery_parse(rep, sizeof rep, address, port) == 0)
            return 0;
    }
    return -1;
}

static int fatal(conn *c, const char *msg)
{
    copy(c->err, sizeof c->err, msg);
    return -2;
}

// mlock held. Media may flow once the transport key is in and, with DAVE, our key is.
static void update_watch(conn *c);
static void update_media(conn *c)
{
    if (c->watch) {
        update_watch(c);
        return;
    }
    int ok = c->healthy;
    if (ok && c->dave_version > 0) {
        DAVEKeyRatchetHandle r = c->dave_ready ? daveSessionGetKeyRatchet(c->dave, c->user_id) : NULL;
        if (r) {
            daveEncryptorSetKeyRatchet(c->enc, r);
            daveKeyRatchetDestroy(r);
        }
        // A new group (op 24, epoch 1) clears dave_ready: the old key must not be used.
        ok = c->dave_ready && (r != NULL || daveEncryptorHasKeyRatchet(c->enc));
    }
    if (!c->enc)
        ok = 0;
    if (ok && !c->media_ok) {
        LOG("stream: media on (DAVE %d)", c->dave_version);
        c->need_idr = 1;
    }
    c->media_ok = ok;
}

// mlock held. The streamer's key for this epoch, one ratchet for the video and one for the sound.
static void update_watch(conn *c)
{
    if (!c->healthy)
        return;
    const int keys = c->dave_version > 0 && c->dave && c->dave_ready;
    DAVEKeyRatchetHandle v = keys ? daveSessionGetKeyRatchet(c->dave, c->streamer) : NULL;
    DAVEKeyRatchetHandle a = keys ? daveSessionGetKeyRatchet(c->dave, c->streamer) : NULL;
    if (keys && !v)
        LOG("stream watch: the DAVE group has no key for %s yet", c->streamer);
    vau_stream_dave(c->dave_version, v, a); // the engine's mutex is taken inside, never the other way round
    if (v)
        daveKeyRatchetDestroy(v);
    if (a)
        daveKeyRatchetDestroy(a);
}

static void dave_failed(const char *source, const char *reason, void *user)
{
    (void)user;
    LOG("stream: DAVE %s: %s", source ? source : "?", reason ? reason : "?");
}

// mlock held.
static void dave_start(conn *c, int version)
{
    c->dave_version = c->pending_version = version;
    if (version <= 0)
        return;
    if (!c->dave)
        c->dave = daveSessionCreate(NULL, "", dave_failed, NULL);
    if (c->dave) {
        // The stream's MLS group is rtc_server_id - 1 (docs/go-live.md).
        daveSessionInit(c->dave, (uint16_t)version, strtoull(c->server_id, NULL, 10) - 1, c->user_id);
        if (c->ext_sender_len)
            daveSessionSetExternalSender(c->dave, c->ext_sender, c->ext_sender_len);
    }
}

// mlock held. A new MLS session: Discord's op 24, or ours after a refused commit or welcome.
static void dave_reset(conn *c, int version)
{
    if (c->dave)
        daveSessionDestroy(c->dave);
    c->dave = NULL;
    c->dave_ready = 0;
    dave_start(c, version);
    update_media(c);
}

static int send_key_package(conn *c)
{
    uint8_t *kp = NULL;
    size_t len = 0;
    pthread_mutex_lock(&mlock);
    if (c->dave)
        daveSessionGetMarshalledKeyPackage(c->dave, &kp, &len);
    pthread_mutex_unlock(&mlock);
    int r = kp ? send_bin(c, 26, kp, len) : 0;
    daveFree(kp);
    return r;
}

static int on_ready(conn *c, cJSON *d)
{
    c->audio_ssrc = (uint32_t)num(d, "ssrc");
    cJSON *s = cJSON_GetArrayItem(cJSON_GetObjectItem(d, "streams"), 0);
    c->video_ssrc = (uint32_t)num(s, "ssrc");
    c->rtx_ssrc = (uint32_t)num(s, "rtx_ssrc");
    int gcm = 0;
    cJSON *m;
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(d, "modes"))
        gcm |= cJSON_IsString(m) && strcmp(m->valuestring, VOICE_MODE_GCM) == 0;
    if (!gcm || (!c->watch && !c->video_ssrc))
        return fatal(c, "Discord's stream server offered no setup this build supports.");
    LOG("stream: ready, audio ssrc %u, video ssrc %u, rtx %u", c->audio_ssrc, c->video_ssrc, c->rtx_ssrc);
    const char *ip = str(d, "ip");
    char address[64];
    uint16_t port = 0;
    if (video_attributes(c, 0) != 0)
        return -1;
    if (!ip || udp_open(c, ip, (int)num(d, "port")) != 0 || discover(c, address, &port) != 0)
        return fatal(c, "Could not reach Discord's stream server.");
    return select_protocol(c, address, port) == 0 ? 0 : -1;
}

// The watched stream's datagrams, until rx_stop. A keepalive every 5 s holds the NAT mapping open.
static void *watch_rx(void *arg)
{
    conn *c = arg;
    uint8_t pkt[1500];
    uint32_t ka = 0;
    int64_t next_ka = 0;
    while (!c->rx_stop) {
        const int64_t now = mono_ms();
        if (now >= next_ka) {
            const uint8_t k[8] = {(uint8_t)ka, (uint8_t)(ka >> 8), (uint8_t)(ka >> 16), (uint8_t)(ka >> 24)};
            (void)send(c->udp, k, sizeof k, MSG_DONTWAIT);
            ka++;
            next_ka = now + 5000;
        }
        const ssize_t n = recv(c->udp, pkt, sizeof pkt, 0); // SO_RCVTIMEO: 200 ms here
        if (n > 0)
            vau_stream_packet(pkt, (size_t)n);
        else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            usleep(50000); // the socket reports an error: the websocket's end decides
    }
    return NULL;
}

// Op 15: everything this server has is the one stream we came for, at full quality.
static int watch_session_up(conn *c, cJSON *d)
{
    cJSON *k = cJSON_GetObjectItem(d, "secret_key");
    if (cJSON_GetArraySize(k) != 32)
        return fatal(c, "Discord's stream server sent a bad key.");
    const char *video = str(d, "video_codec");
    pthread_mutex_lock(&mlock);
    for (int i = 0; i < 32; i++)
        c->key[i] = (uint8_t)json_item_int(cJSON_GetArrayItem(k, i), 0);
    vau_stream_attach(c->udp, c->key, c->audio_ssrc, c->streamer);
    if (c->seen.user_id[0])
        vau_stream_map(&c->seen);
    dave_start(c, (int)num(d, "dave_protocol_version"));
    c->healthy = 1;
    update_watch(c);
    pthread_mutex_unlock(&mlock);
    LOG("stream watch: session up, video codec %s, DAVE version %d", video ? video : "-", c->dave_version);
    if (video && strcmp(video, "H264") != 0)
        LOG("stream watch: the server chose %s; this console decodes H.264 only", video);
    struct timeval tv = {.tv_usec = 200000};
    setsockopt(c->udp, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    c->rx_started = pthread_create(&c->rx, NULL, watch_rx, c) == 0;
    if (!c->rx_started)
        return fatal(c, "Could not start receiving the stream.");
    if (send_plain(c, voice_json_sink_wants_any(100)) != 0)
        return -1;
    return send_key_package(c);
}

static int on_session(conn *c, cJSON *d)
{
    if (c->watch)
        return watch_session_up(c, d);
    const char *video = str(d, "video_codec");
    if (!video || strcmp(video, "H264") != 0)
        return fatal(c, "Discord's stream server did not take H.264.");
    cJSON *k = cJSON_GetObjectItem(d, "secret_key");
    if (cJSON_GetArraySize(k) != 32)
        return fatal(c, "Discord's stream server sent a bad key.");
    pthread_mutex_lock(&mlock);
    for (int i = 0; i < 32; i++)
        c->key[i] = (uint8_t)json_item_int(cJSON_GetArrayItem(k, i), 0);
    dave_start(c, (int)num(d, "dave_protocol_version"));
    c->enc = daveEncryptorCreate();
    if (c->enc) {
        daveEncryptorAssignSsrcToCodec(c->enc, c->audio_ssrc, DAVE_CODEC_OPUS);
        daveEncryptorAssignSsrcToCodec(c->enc, c->video_ssrc, DAVE_CODEC_H264);
        daveEncryptorSetPassthroughMode(c->enc, false);
    }
    c->t0 = mono_ms();
    c->healthy = 1;
    update_media(c);
    media = c;
    pthread_mutex_unlock(&mlock);
    LOG("stream: session up, video H264, DAVE version %d", c->dave_version);
    // Soundshare speaking, then the video on, before any media.
    if (send_plain(c, voice_json_speaking(2, c->audio_ssrc)) != 0 || video_attributes(c, 1) != 0)
        return -1;
    c->announced = 1;
    set_state("live", "");
    return send_key_package(c);
}

static size_t recognized(conn *c, const char *ids[MAX_USERS + 1])
{
    size_t n = 0;
    int me = 0;
    for (int i = 0; i < c->n_users; i++) {
        ids[n++] = c->users[i];
        me |= strcmp(c->users[i], c->user_id) == 0;
    }
    if (!me)
        ids[n++] = c->user_id;
    return n;
}

static void users_add(conn *c, const char *id)
{
    for (int i = 0; i < c->n_users; i++)
        if (strcmp(c->users[i], id) == 0)
            return;
    if (c->n_users < MAX_USERS)
        copy(c->users[c->n_users++], IDS, id);
}

static void users_remove(conn *c, const char *id)
{
    for (int i = 0; i < c->n_users; i++)
        if (strcmp(c->users[i], id) == 0) {
            memmove(c->users[i], c->users[i + 1], (size_t)(c->n_users - i - 1) * IDS);
            c->n_users--;
            return;
        }
}

static void dave_ready(conn *c)
{
    pthread_mutex_lock(&mlock);
    c->dave_ready = 1;
    update_media(c);
    pthread_mutex_unlock(&mlock);
    if (!c->watch)
        bc_request_keyframe(); // a new viewer needs a picture to start from
}

static void on_binary(conn *c, const uint8_t *msg, size_t len)
{
    voice_bin b;
    if (voice_bin_parse(msg, len, &b) != 0)
        return;
    if (b.seq >= 0)
        c->seq_ack = b.seq;
    LOG("stream: DAVE op %d, %zu bytes", b.op, b.len);
    if (b.op == 25) {
        if (b.len <= sizeof c->ext_sender) {
            memcpy(c->ext_sender, b.payload, b.len);
            c->ext_sender_len = b.len;
        }
        pthread_mutex_lock(&mlock);
        if (c->dave)
            daveSessionSetExternalSender(c->dave, b.payload, b.len);
        pthread_mutex_unlock(&mlock);
    } else if (b.op == 27 && c->dave && b.len >= 2) {
        const char *ids[MAX_USERS + 1];
        size_t n_ids = recognized(c, ids);
        uint8_t *out = NULL;
        size_t out_len = 0;
        pthread_mutex_lock(&mlock);
        daveSessionProcessProposals(c->dave, b.payload, b.len, ids, n_ids, &out, &out_len);
        pthread_mutex_unlock(&mlock);
        LOG("stream: DAVE proposals with %zu recognized users, commit %zu bytes", n_ids, out_len);
        if (out && out_len)
            send_bin(c, 28, out, out_len);
        if (out)
            daveFree(out);
        if (out_len)
            dave_ready(c);
    } else if ((b.op == 29 || b.op == 30) && c->dave && b.len >= 2) {
        int64_t tid = b.payload[0] << 8 | b.payload[1];
        const char *what = b.op == 29 ? "commit" : "welcome";
        int failed, ignored = 0;
        pthread_mutex_lock(&mlock);
        if (b.op == 29) {
            DAVECommitResultHandle r = daveSessionProcessCommit(c->dave, b.payload + 2, b.len - 2);
            failed = !r || daveCommitResultIsFailed(r);
            ignored = !failed && daveCommitResultIsIgnored(r);
            if (r)
                daveCommitResultDestroy(r);
        } else {
            const char *ids[MAX_USERS + 1];
            size_t n_ids = recognized(c, ids);
            DAVEWelcomeResultHandle r = daveSessionProcessWelcome(c->dave, b.payload + 2, b.len - 2, ids, n_ids);
            failed = !r;
            if (r)
                daveWelcomeResultDestroy(r);
        }
        pthread_mutex_unlock(&mlock);
        LOG("stream: DAVE %s %s, transition %lld", what, failed ? "failed" : ignored ? "ignored" : "ok", (long long)tid);
        if (failed)
            dave_log_refused("stream", what, b.payload + 2, b.len - 2);
        if (ignored || (failed && b.op == 29 && !c->dave_ready))
            return; // the others' commit while we wait to be added (voice.c dave_commit_or_welcome)
        if (failed) {
            // As the call does (voice.c): op 31 alone leaves us in a group we cannot follow. Discord adds us
            // again with a new key package (op 26) from a reset MLS state.
            if (++c->readds > 3) { // serve() ends the connection: a watch is asked for again by its viewer
                snprintf(c->err, sizeof c->err, "The stream's encryption group keeps refusing us.");
                return;
            }
            LOG("stream: asking to be added to the DAVE group again (%d of 3) with a new key package", c->readds);
            send_plain(c, voice_json_transition(31, tid));
            pthread_mutex_lock(&mlock);
            dave_reset(c, c->dave_version);
            pthread_mutex_unlock(&mlock);
            send_key_package(c);
            return;
        }
        c->readds = 0;
        if (tid)
            send_plain(c, voice_json_transition(23, tid));
        dave_ready(c);
    }
}

static int on_text(conn *c, const char *json)
{
    cJSON *m = cJSON_Parse(json);
    if (!m)
        return 0;
    if (cJSON_IsNumber(cJSON_GetObjectItem(m, "seq")))
        c->seq_ack = num(m, "seq");
    int code = (int)num(m, "op");
    cJSON *d = cJSON_GetObjectItem(m, "d");
    int r = 0;
    switch (code) {
    case 8: // HELLO
        c->hb_ms = num(d, "heartbeat_interval");
        if (c->hb_ms < 1000)
            c->hb_ms = 1000;
        c->next_hb = mono_ms() + c->hb_ms;
        break;
    case 2:
        r = on_ready(c, d);
        break;
    case 4:
        r = on_session(c, d);
        break;
    case 6:
        c->hb_acked = 1;
        break;
    case 12: { // a user's video SSRCs: the streamer's are what we came for
        voice_video_user u;
        if (!c->watch || voice_op12_parse(d, &u) != 0)
            break;
        LOG("stream watch: op 12 user %s audio %u video %u rtx %u, %d streams", u.user_id, u.audio_ssrc, u.video_ssrc,
            u.rtx_ssrc, u.n_streams);
        if (strcmp(u.user_id, c->streamer) == 0)
            c->seen = u;
        vau_stream_map(&u); // nothing before the session is up: watch_session_up gives it again
        break;
    }
    case 11: {
        cJSON *u;
        cJSON_ArrayForEach(u, cJSON_GetObjectItem(d, "user_ids"))
            if (cJSON_IsString(u))
                users_add(c, u->valuestring);
        break;
    }
    case 13:
        if (str(d, "user_id"))
            users_remove(c, str(d, "user_id"));
        break;
    case 21: { // PREPARE_TRANSITION
        int64_t tid = num(d, "transition_id");
        c->pending_version = (int)num(d, "protocol_version");
        if (tid == 0) {
            pthread_mutex_lock(&mlock);
            c->dave_version = c->pending_version;
            update_media(c);
            pthread_mutex_unlock(&mlock);
        } else
            r = send_plain(c, voice_json_transition(23, tid));
        break;
    }
    case 22: // EXECUTE_TRANSITION
        pthread_mutex_lock(&mlock);
        c->dave_version = c->pending_version;
        update_media(c);
        pthread_mutex_unlock(&mlock);
        break;
    case 24: // PREPARE_EPOCH; epoch 1 starts a new group
        if (num(d, "epoch") == 1) {
            pthread_mutex_lock(&mlock);
            dave_reset(c, (int)num(d, "protocol_version"));
            pthread_mutex_unlock(&mlock);
            c->readds = 0; // a new group gets its own re-adds
            r = send_key_package(c);
        }
        break;
    default: { // once per opcode, without logging the server's payload
        static uint64_t seen;
        if (code >= 0 && code < 64 && !(seen >> code & 1)) {
            seen |= 1ull << code;
            LOG("stream: op %d not handled (%zu bytes)", code, strlen(json));
        }
    }
    }
    cJSON_Delete(m);
    return r;
}

// A connection of an older generation (Go Live stopped and started again) is not wanted:
// it must make way for the new one, which waits for it (connect_locked).
static int still_wanted(const conn *c)
{
    pthread_mutex_lock(&lock);
    int w = c->watch ? watch_open && c->gen == watch_gen : want && c->gen == gen;
    pthread_mutex_unlock(&lock);
    return w && voice_wanted();
}

// serve()'s thread. Asks for a keyframe when one is due: every KEY_EVERY_MS for late joiners, and when one is
// wanted. A request less than KEY_ASK_MS after the last wanted one waits its turn: it used to be forgotten, and a viewer
// who had lost the picture stayed frozen until they asked again or the periodic keyframe came. The same when the capture
// refuses (200 ms after its last one, e.g. a PLI right after the periodic keyframe): the next turn asks again.
static void key_due(conn *c, int64_t now, int asked)
{
    if (asked)
        c->key_wanted = 1;
    if (!c->media_ok || (now < c->next_key && !(c->key_wanted && now - c->last_asked >= KEY_ASK_MS)))
        return;
    const int wanted = atomic_exchange(&c->key_wanted, 0); // before asking: one wanted from here on is a new one
    if (!bc_request_keyframe()) {
        if (wanted)
            c->key_wanted = 1;
        return;
    }
    c->next_key = now + KEY_EVERY_MS;
    if (wanted) // the periodic one does not hold back a viewer who asks right after it
        c->last_asked = now;
}

// The websocket's life. Returns the close code, 0 when stopped, -1 dropped, -2 fatal.
static int serve(conn *c)
{
    if (identify(c) != 0)
        return -1;
    c->hb_acked = 1;
    int64_t next_log = mono_ms() + 5000;
    for (;;) {
        if (!still_wanted(c))
            return 0;
        if (c->spent) {
            snprintf(c->err, sizeof c->err, "Go Live ran for too long in one go. Start it again.");
            return -2;
        }
        int64_t now = mono_ms();
        if (c->next_hb && now >= c->next_hb) {
            if (!c->hb_acked)
                return -1;
            c->hb_sent = now;
            c->hb_acked = 0;
            if (send_plain(c, voice_json_heartbeat(now, c->seq_ack)) != 0)
                return -1;
            c->next_hb = now + c->hb_ms;
        }
        // A viewer who lost the picture asks (PLI/FIR); otherwise one every KEY_EVERY_MS for late
        // joiners (key_due). Each keyframe is several times a normal frame, so not every second any more.
        const int asked = c->watch ? 0 : read_rtcp(c); // watch_rx reads a watched stream's socket
        key_due(c, now, asked);
        if (c->watch) {
            if (now >= next_log) {
                vau_stream_info i;
                vau_stream_get(&i);
                LOG("stream watch: %s, %u video packets, %u sound frames, DAVE %d ready %d, %d users", c->streamer,
                    i.packets, i.audio, c->dave_version, c->dave_ready, c->n_users);
                next_log = now + 5000;
            }
        } else if (now >= next_log) {
            pthread_mutex_lock(&mlock);
            LOG("stream: sent %u frames, %u audio, %u packets, %u dropped; media %d, DAVE %d ready %d, %d users; "
                "video %llu kbit/s",
                c->sent_frames, c->sent_audio, c->sent_packets, c->dropped, c->media_ok, c->dave_version,
                c->dave_ready, c->n_users, (unsigned long long)(c->video_bytes * 8 / 1000 / 5));
            c->video_bytes = 0;
            pthread_mutex_unlock(&mlock);
            pthread_mutex_lock(&mlock); // on_video writes these
            if (c->sent_frames)
                LOG("stream: frame gaps vs period (5 s) in <.5 %u <.9 %u ~1 %u <1.5 %u <2.5 %u more %u; "
                    "stamped <.5 %u <.9 %u ~1 %u <1.5 %u <2.5 %u more %u; longest send %lld us",
                    c->in_gaps[0], c->in_gaps[1], c->in_gaps[2], c->in_gaps[3], c->in_gaps[4], c->in_gaps[5],
                    c->ts_gaps[0], c->ts_gaps[1], c->ts_gaps[2], c->ts_gaps[3], c->ts_gaps[4], c->ts_gaps[5],
                    (long long)c->longest_send_us);
            if (c->gaps_seen)
                LOG("stream: the capture gave no frame for %d ms or more %u times in 5 s (longest %u ms)", GAP_MS,
                    c->gaps_seen, c->gap_longest_ms);
            c->gaps_seen = c->gap_longest_ms = 0;
            memset(c->in_gaps, 0, sizeof c->in_gaps);
            memset(c->ts_gaps, 0, sizeof c->ts_gaps);
            c->longest_send_us = 0;
            pthread_mutex_unlock(&mlock);
            const rtcp_stats *r = &c->rtcp_v;
            if (c->rtcp_in) // jitter: 90 kHz video clock
                LOG("stream: viewers report (5 s, %u RTCP, %u unreadable): %u reports, lost up to %u%%, total %d, "
                    "jitter up to %u ms, %u packets asked again, %u RTX, %u ring misses, "
                    "%u PLI, %u FIR, estimate %u kbit/s",
                    c->rtcp_in, c->rtcp_bad, r->reports, r->max_fraction * 100 / 256, (int)r->cumulative,
                    (unsigned)(r->max_jitter / 90), r->nack_packets, c->rtx_sent, c->rtx_missed,
                    r->pli, r->fir, (unsigned)(r->remb_bps / 1000));
            const int32_t total = r->cumulative; // a running total: kept across windows
            memset(&c->rtcp_v, 0, sizeof c->rtcp_v);
            c->rtcp_v.cumulative = total;
            c->rtcp_in = c->rtcp_bad = 0;
            c->rtx_sent = c->rtx_missed = 0;
            next_log = now + 5000;
        }
        int m = ws_recv(&c->ws, c->watch ? 200 : RTCP_POLL_MS); // each turn reads the viewers' reports too
        if (m == 0)
            continue;
        if (m == WS_CLOSE)
            return c->ws.close_code;
        if (m < 0)
            return -1;
        if (m == WS_BINARY) {
            on_binary(c, c->ws.msg, c->ws.msg_len);
            if (c->readds > 3)
                return -2;
            continue;
        }
        int r = on_text(c, (const char *)c->ws.msg);
        if (r)
            return r;
    }
}

static void connect_locked(void);
static void watch_ended(conn *c, int code);

static void *stream_main(void *arg)
{
    conn *c = arg;
    char url[400];
    snprintf(url, sizeof url, "wss://%s/?v=8", c->endpoint);
    int code = -1;
    if (ws_open(&c->ws, url) == 0) {
        code = serve(c);
        if (c->announced) {
            send_plain(c, voice_json_speaking(0, c->audio_ssrc));
            video_attributes(c, 0);
        }
        ws_close(&c->ws, 1000);
    } else
        tls_close(&c->ws.tls);
    if (c->watch) {
        watch_ended(c, code);
        return NULL;
    }
    pthread_mutex_lock(&mlock);
    media = NULL;
    pthread_mutex_unlock(&mlock);
    LOG("stream: connection ended (%d): %u frames, %u audio, %u packets", code, c->sent_frames, c->sent_audio,
        c->sent_packets);
    const char *why = code == -2 ? c->err
                      : code == 4017 ? "Discord asked for end-to-end encryption the stream did not set up."
                      : code != 0    ? "Lost Discord's stream server."
                                     : NULL;
    pthread_mutex_lock(&lock);
    const int current = c->gen == gen;
    if (current) {
        if (want) { // ended by itself: take the stream down at Discord too
            cJSON *d = cJSON_CreateObject();
            cJSON_AddStringToObject(d, "stream_key", key_);
            gw_push(19, d);
            want = 0;
        }
        rtc_server[0] = endpoint[0] = token[0] = 0;
    }
    running = 0;
    if (!current)
        connect_locked(); // the newer stream's details may have come while this one ended
    pthread_mutex_unlock(&lock);
    if (current) {
        set_state(why ? "error" : "off", why ? why : "");
        bc_stop(); // the picture has nowhere to go
    }
    if (c->enc)
        daveEncryptorDestroy(c->enc);
    if (c->dave)
        daveSessionDestroy(c->dave);
    if (c->udp >= 0)
        close(c->udp);
    free(c);
    return NULL;
}

// lock held. Both halves of the server's answer are in: open the connection.
static void connect_locked(void)
{
    if (running || !want || !rtc_server[0] || !endpoint[0] || !token[0])
        return;
    conn *c = calloc(1, sizeof *c);
    if (!c)
        return;
    c->gen = gen;
    c->udp = -1;
    c->seq_ack = -1;
    copy(c->endpoint, sizeof c->endpoint, endpoint);
    copy(c->token, sizeof c->token, token);
    copy(c->server_id, sizeof c->server_id, rtc_server);
    copy(c->user_id, sizeof c->user_id, self);
    copy(c->session_id, sizeof c->session_id, session);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t th;
    if (pthread_create(&th, &attr, stream_main, c) == 0)
        running = 1;
    else
        free(c);
}

// ---- watching (stream_watch.h) ----------------------------------------------------

static void key_op(int code, const char *key) // lock held
{
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "stream_key", key);
    gw_push(code, d);
}

static void watch_connect(void) // lock held
{
    if (watch_running || !watch_open)
        return; // an older connection ends first (still_wanted): watch_ended comes back here
    conn *c = calloc(1, sizeof *c);
    if (!c)
        return;
    c->gen = watch_gen;
    c->watch = 1;
    c->udp = -1;
    c->seq_ack = -1;
    copy(c->endpoint, sizeof c->endpoint, sw.endpoint);
    copy(c->token, sizeof c->token, sw.token);
    copy(c->server_id, sizeof c->server_id, sw.rtc_server);
    copy(c->user_id, sizeof c->user_id, watch_self);
    copy(c->session_id, sizeof c->session_id, watch_session);
    copy(c->streamer, sizeof c->streamer, sw.user);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_t th;
    if (pthread_create(&th, &attr, stream_main, c) == 0)
        watch_running = 1;
    else
        free(c);
    pthread_attr_destroy(&attr);
}

static void watch_do(int todo) // lock held
{
    if (todo & (SW_DO_LEAVE | SW_DO_CLOSE)) {
        watch_open = 0;
        watch_gen++;
    }
    if (todo & SW_DO_LEAVE) {
        LOG("stream watch: leaving %s (op 19)", sw.old_key);
        key_op(19, sw.old_key);
    }
    if (todo & SW_DO_WATCH) {
        LOG("stream watch: asking to watch %s (op 20)", sw.key);
        key_op(20, sw.key);
    }
    if (todo & SW_DO_CONNECT) {
        watch_open = 1;
        watch_gen++;
        watch_connect();
    }
}

// The watch connection's thread, at its end: frees everything it had.
static void watch_ended(conn *c, int code)
{
    if (c->rx_started) {
        c->rx_stop = 1;
        pthread_join(c->rx, NULL);
    }
    vau_stream_detach(); // before the socket closes: the engine sends keyframe requests on it
    char why[200];
    copy(why, sizeof why, code == -2 ? c->err : code == 4017 ? "Discord asked for end-to-end encryption the watch did not set up"
                                                             : "Lost Discord's stream server");
    LOG("stream watch: connection ended (code %d)%s%s", code, code ? ": " : "", code ? why : "");
    if (c->dave)
        daveSessionDestroy(c->dave);
    if (c->udp >= 0)
        close(c->udp);
    pthread_mutex_lock(&lock);
    const int current = watch_open && c->gen == watch_gen;
    watch_running = 0;
    if (current && code == 0) {
        watch_open = 0; // the call ended under it: watch_main leaves the stream next
    } else if (current) {
        char line[96];
        snprintf(line, sizeof line, "%.60s (code %d)", why, code);
        watch_do(sw_on_lost(&sw, line, mono_ms()));
    } else {
        watch_connect(); // a newer one was waiting for this one
    }
    pthread_mutex_unlock(&lock);
    free(c);
}

// Runs while a viewer looks or a watch is open: 10 times a second it compares what is wanted with
// what is. video_mode Off and the app leaving the screen come through vau_video_mode.
static void *watch_main(void *arg)
{
    (void)arg;
    int shown = -1;
    for (;;) {
        char g[IDS], ch[IDS], me[IDS], sess[64];
        const int in_call = voice_current(g, ch, me, sess);
        const int allowed = vau_video_mode() != VMODE_OFF;
        char user[SW_ID], error[96];
        pthread_mutex_lock(&lock);
        if (in_call) {
            copy(watch_session, sizeof watch_session, sess);
            copy(watch_self, sizeof watch_self, me);
        }
        const int64_t now = mono_ms();
        watch_do(sw_tick(&sw, allowed, in_call ? g : "", in_call ? ch : "", in_call ? me : "", now));
        const int state = sw.state, done = state == SW_IDLE && !watch_running && now - sw.viewed_ms > SW_VIEW_MS;
        copy(user, sizeof user, sw.user);
        copy(error, sizeof error, sw.error);
        if (done)
            watch_ticking = 0;
        pthread_mutex_unlock(&lock);
        if (state != shown) {
            LOG("stream watch: %s%s%s%s", sw_state_name(state), user[0] ? " " : "", user, state == SW_FAILED ? ":" : "");
            if (state == SW_FAILED)
                LOG("stream watch: failed: %s", error);
            shown = state;
        }
        vau_stream_note(user[0] ? user : NULL, sw_state_name(state), error);
        if (done)
            return NULL;
        usleep(100000);
    }
}

// The engine's hook (a web thread): the app asked for a frame of this user's Go Live.
static void watch_viewed(const char *streamer)
{
    pthread_mutex_lock(&lock);
    sw_view(&sw, streamer, mono_ms());
    if (!watch_ticking) {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 256 * 1024);
        pthread_t th;
        watch_ticking = pthread_create(&th, &attr, watch_main, NULL) == 0;
        pthread_attr_destroy(&attr);
    }
    pthread_mutex_unlock(&lock);
}

int stream_start(void)
{
    char g[IDS], ch[IDS], me[IDS], sess[64];
    if (!voice_current(g, ch, me, sess)) {
        set_state("error", "Join a call first.");
        return -1;
    }
    pthread_mutex_lock(&lock);
    if (want) {
        pthread_mutex_unlock(&lock);
        return 0;
    }
    want = 1;
    gen++;
    created = 0;
    viewers = 0;
    rtc_server[0] = endpoint[0] = token[0] = 0; // the last stream's, if its connection still ends
    copy(guild, sizeof guild, g);
    copy(channel, sizeof channel, ch);
    copy(self, sizeof self, me);
    copy(session, sizeof session, sess);
    if (g[0])
        snprintf(key_, sizeof key_, "guild:%s:%s:%s", g, ch, me);
    else
        snprintf(key_, sizeof key_, "call:%s:%s", ch, me);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "type", g[0] ? "guild" : "call");
    cJSON_AddItemToObject(d, "guild_id", g[0] ? cJSON_CreateString(g) : cJSON_CreateNull());
    cJSON_AddStringToObject(d, "channel_id", ch);
    cJSON_AddNullToObject(d, "preferred_region");
    gw_push(18, d);
    d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "stream_key", key_);
    cJSON_AddFalseToObject(d, "paused");
    gw_push(22, d);
    pthread_mutex_unlock(&lock);
    set_state("starting", "");
    LOG("stream: asked for %s", key_);
    return 0;
}

void stream_stop(void)
{
    pthread_mutex_lock(&lock);
    if (want) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "stream_key", key_);
        gw_push(19, d);
    }
    want = 0;
    pthread_mutex_unlock(&lock);
    if (!running)
        set_state("off", "");
}

void stream_on_dispatch(const char *type, cJSON *d)
{
    const char *k = str(d, "stream_key");
    pthread_mutex_lock(&lock);
    if (sw_mine(&sw, k)) { // the Go Live we watch
        const int64_t now = mono_ms();
        int todo = 0;
        if (strcmp(type, "STREAM_CREATE") == 0)
            todo = sw_on_create(&sw, str(d, "rtc_server_id"), now);
        else if (strcmp(type, "STREAM_SERVER_UPDATE") == 0)
            todo = sw_on_server(&sw, str(d, "endpoint"), str(d, "token"), now);
        else if (strcmp(type, "STREAM_DELETE") == 0) {
            LOG("stream watch: STREAM_DELETE reason %s%s", str(d, "reason") ? str(d, "reason") : "-",
                cJSON_IsTrue(cJSON_GetObjectItem(d, "unavailable")) ? " (unavailable)" : "");
            todo = sw_on_delete(&sw, str(d, "reason"), now);
        }
        watch_do(todo);
        pthread_mutex_unlock(&lock);
        return;
    }
    if (!want || !k || strcmp(k, key_) != 0) {
        pthread_mutex_unlock(&lock);
        return;
    }
    if (strcmp(type, "STREAM_CREATE") == 0) {
        created = 1;
        copy(rtc_server, sizeof rtc_server, str(d, "rtc_server_id"));
        connect_locked();
    } else if (strcmp(type, "STREAM_SERVER_UPDATE") == 0) {
        copy(endpoint, sizeof endpoint, str(d, "endpoint"));
        copy(token, sizeof token, str(d, "token"));
        connect_locked();
    } else if (strcmp(type, "STREAM_UPDATE") == 0) {
        viewers = cJSON_GetArraySize(cJSON_GetObjectItem(d, "viewer_ids"));
        LOG("stream: %d watching", viewers);
    } else if (strcmp(type, "STREAM_DELETE") == 0 && !created) {
        LOG("stream: the previous stream's end, ignored");
    } else if (strcmp(type, "STREAM_DELETE") == 0 && !cJSON_IsTrue(cJSON_GetObjectItem(d, "unavailable"))) {
        LOG("stream: Discord ended the stream (%s)", str(d, "reason") ? str(d, "reason") : "?");
        want = 0;
        if (!running) { // no connection to end it: say so here, and stop the picture
            pthread_mutex_unlock(&lock);
            set_state("off", "");
            bc_stop();
            return;
        }
    }
    pthread_mutex_unlock(&lock);
}

int stream_golive(int on, const char **why)
{
    if (!on) {
        stream_stop();
        bc_stop();
        return 0;
    }
    if (bc_start() != 0) {
        *why = bc_error();
        return -1;
    }
    if (stream_start() != 0) {
        bc_stop();
        *why = stream_error();
        return -1;
    }
    return 0;
}
