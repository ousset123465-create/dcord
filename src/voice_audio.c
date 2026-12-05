#include "voice_audio.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "audio_limiter.h"
#include "mic_agc.h"
#include "headset_volume.h"
#include "core_key.h"
#include "log.h"
#include "pcm_stream.h"
#include "pcm_clients.h"
#include "voice_relay.h"
#include "overlay.h"
#include "overlay_lists.h"
#include "user_audio.h"
#include "controller_voice.h"
#include "notify.h"
#ifdef __PROSPERO__
#include "broadcast.h"
#endif
#include "prefs.h"
#include "audio_route.h"
#include "voice_proto.h"
#include "voice_video.h"
#include "video_decode.h"
#include "video_policy.h"
#include "video_keyreq.h"
#include "video_recover.h"
#include "video_frame.h"
#include "stream_watch.h"
#include <stdatomic.h>
#include "voice.h"

#ifdef __PROSPERO__
int32_t sceShellCoreUtilGetUmmStatus(int32_t user, void *out8);
int32_t sceShellCoreUtilSwitchMicMute(int32_t userId, int32_t mode);
int sceUserServiceInitialize(void *params);
int sceUserServiceGetForegroundUser(int32_t *user);
#endif

#define RMS_THRESHOLD 150 // speech frame RMS (DualSense mic: ~20-50 in quiet, hundreds+ in speech)
#define HANG_FRAMES 40    // 800 ms after the last speech frame: no drop-outs between words
#define MIC_LAG_FRAMES 4  // more mic than this waiting (80 ms): drop the oldest, keep latency low
#define MIC_GAP_MS 100    // no mic data this long while speaking: fill with silence
#define MAX_PEERS 99 // speakers we decode at once; matches the 99 users voice.c tracks
#define MIC_CAP (VAU_RATE / 2) // half a second of mic; older samples go
#define OUT_CAP 8              // playback frames queued for the app (160 ms)
#define OUT_FRAME_BYTES (4 * VAU_FRAME) // one stereo 20 ms frame as bytes
#define SPEAK_MS 300
#define KEEPALIVE_MS 5000
#define REQ_CAP 8
#define TICK_MS 20
#define VMAP_MAX 256      // video/RTX SSRCs we know a user for: 25 cameras of 5 and to spare (64 lost some in a big call)
#define CONCEAL_MAX 3     // frames (60 ms) made up for a speaker whose next packet is missing, then silence
#define EXT_TAIL_TICKS 25 // a USB or Bluetooth headset gets silence this long (500 ms) after the last voice
#define EXT_LOW (VAU_RATE * 30 / 1000)  // its queue (ext_out), nominally 40 to 60 ms: below this it is stretched,
#define EXT_HIGH (VAU_RATE * 80 / 1000) // above this it is squeezed, one sample in 960 (ext_push)
#define RX_AUDIO_BUDGET 64 // audio datagrams rx() opens per tick: 64 speakers at 50 pps (video is outside it)
#define TRIM_POPS 12 // a speaker's queue that never fell below TRIM_KEEP frames in this many pops (240 ms) is cut
#define TRIM_KEEP 1  // to this: one frame of margin is all the jitter of those pops needed
#define OUT_STALE_MS 60 // a tick this far behind its time (the engine was held): its mix is dropped, not queued

// ---- pure pieces ---------------------------------------------------------------

OpusEncoder *vau_encoder_new(void)
{
    int err = OPUS_OK;
    OpusEncoder *e = opus_encoder_create(VAU_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (!e || err != OPUS_OK) {
        if (e)
            opus_encoder_destroy(e);
        return NULL;
    }
    opus_encoder_ctl(e, OPUS_SET_BITRATE(64000));
    return e;
}

OpusDecoder *vau_decoder_new(void)
{
    int err = OPUS_OK;
    OpusDecoder *d = opus_decoder_create(VAU_RATE, 2, &err);
    if (!d || err != OPUS_OK) {
        if (d)
            opus_decoder_destroy(d);
        return NULL;
    }
    return d;
}

int vau_vad_frame(vau_vad *v, const int16_t *mono, int n)
{
    int64_t e = 0;
    for (int i = 0; i < n; i++)
        e += (int64_t)mono[i] * mono[i];
    const double threshold = v->threshold > 0 ? v->threshold : RMS_THRESHOLD;
    if (n > 0 && e / n > threshold * threshold)
        v->hang = HANG_FRAMES;
    else if (v->hang > 0)
        v->hang--;
    return v->hang > 0;
}

void vau_rtp_header(uint8_t out[12], uint16_t seq, uint32_t ts, uint32_t ssrc)
{
    out[0] = 0x80;
    out[1] = VAU_RTP_PT;
    out[2] = seq >> 8;
    out[3] = (uint8_t)seq;
    out[4] = ts >> 24;
    out[5] = ts >> 16;
    out[6] = ts >> 8;
    out[7] = (uint8_t)ts;
    out[8] = ssrc >> 24;
    out[9] = ssrc >> 16;
    out[10] = ssrc >> 8;
    out[11] = (uint8_t)ssrc;
}

int vau_rtp_parse(const uint8_t *p, size_t n, vau_rtp *r)
{
    if (n < 12 || (p[0] >> 6) != 2 || (p[1] & 0x7f) != VAU_RTP_PT)
        return -1;
    size_t off = 12 + 4 * (size_t)(p[0] & 0x0f);
    if (p[0] & 0x10) { // extension: profile, length in 32-bit words, then the words
        if (n < off + 4)
            return -1;
        off += 4 + 4 * (size_t)(p[off + 2] << 8 | p[off + 3]);
    }
    size_t end = n;
    if (p[0] & 0x20) { // padding: the last octet counts the padding, itself included
        size_t pad = p[n - 1];
        if (pad == 0 || pad > n)
            return -1;
        end = n - pad;
    }
    if (off > end)
        return -1;
    r->seq = (uint16_t)(p[2] << 8 | p[3]);
    r->ts = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
    r->ssrc = (uint32_t)p[8] << 24 | (uint32_t)p[9] << 16 | (uint32_t)p[10] << 8 | p[11];
    r->off = off;
    r->len = end - off;
    return 0;
}

// Discord's silence frame: sent and received as it is, never DAVE-encrypted (discord.js).
static int is_silence(const uint8_t *p, size_t n)
{
    return n == 3 && p[0] == 0xf8 && p[1] == 0xff && p[2] == 0xfe;
}

size_t vau_build_packet(DAVEEncryptorHandle enc, const uint8_t key[32], uint32_t ssrc, uint16_t seq,
                        uint32_t ts, uint32_t counter, const uint8_t *opus, size_t n, uint8_t *out, size_t cap)
{
    uint8_t body[VAU_MAX_PKT], plain[VAU_MAX_PKT];
    const uint8_t *payload = opus;
    size_t m = n;
    if (enc && !is_silence(opus, n)) {
        size_t room = daveEncryptorGetMaxCiphertextByteSize(enc, DAVE_MEDIA_TYPE_AUDIO, n);
        if (room > sizeof body || daveEncryptorEncrypt(enc, DAVE_MEDIA_TYPE_AUDIO, ssrc, opus, n, body, room,
                                                       &m) != DAVE_ENCRYPTOR_RESULT_CODE_SUCCESS)
            return 0;
        payload = body;
    }
    if (12 + m > sizeof plain)
        return 0;
    vau_rtp_header(plain, seq, ts, ssrc);
    memcpy(plain + 12, payload, m);
    return voice_gcm_seal(key, counter, plain, 12 + m, out, cap);
}

size_t vau_open_packet(DAVEDecryptorHandle dec, const uint8_t key[32], const uint8_t *pkt, size_t n,
                       uint8_t *out, size_t cap, uint32_t *ssrc)
{
    uint8_t plain[VAU_MAX_PKT];
    if (n < 2 || (pkt[1] & 0x7f) != VAU_RTP_PT || n > VAU_MAX_PKT)
        return 0;
    size_t pn = voice_gcm_open(key, pkt, n, plain, sizeof plain);
    vau_rtp r;
    if (!pn || vau_rtp_parse(plain, pn, &r) != 0 || r.len == 0 || r.len > cap)
        return 0;
    if (ssrc)
        *ssrc = r.ssrc;
    const uint8_t *payload = plain + r.off;
    if (!dec || is_silence(payload, r.len)) {
        memcpy(out, payload, r.len);
        return r.len;
    }
    size_t got = 0;
    if (daveDecryptorDecrypt(dec, DAVE_MEDIA_TYPE_AUDIO, payload, r.len, out, cap, &got) !=
        DAVE_DECRYPTOR_RESULT_CODE_SUCCESS)
        return 0;
    return got;
}

void vau_fifo_push(vau_fifo *f, const int16_t *stereo)
{
    if (f->count == VAU_FIFO) { // full: the oldest frame goes
        f->head = (f->head + 1) % VAU_FIFO;
        f->count--;
    }
    memcpy(f->pcm[(f->head + f->count) % VAU_FIFO], stereo, sizeof f->pcm[0]);
    f->count++;
}

int vau_fifo_pop(vau_fifo *f, int16_t *stereo)
{
    if (!f->primed) {
        if (f->count < 2)
            return 0;
        f->primed = 1;
    }
    if (f->count == 0) { // ran dry: wait for two frames again
        f->primed = 0;
        return 0;
    }
    memcpy(stereo, f->pcm[f->head], sizeof f->pcm[0]);
    f->head = (f->head + 1) % VAU_FIFO;
    f->count--;
    return 1;
}

void vau_mix_add(int32_t *acc, const int16_t *stereo)
{
    for (int i = 0; i < 2 * VAU_FRAME; i++)
        acc[i] += stereo[i];
}

static audio_limiter voice_limiter;

void vau_mix_out(const int32_t *acc, int16_t *stereo)
{
    float pcm[2 * VAU_FRAME];
    for (int i = 0; i < 2 * VAU_FRAME; i++)
        pcm[i] = acc[i] / 32768.0f;
    audio_limit(&voice_limiter, pcm, VAU_FRAME, 2, VAU_RATE);
    for (int i = 0; i < 2 * VAU_FRAME; i++)
        stereo[i] = (int16_t)(pcm[i] * 32768.0f);
}

int vau_loopback(uint32_t addr_be)
{
    return (ntohl(addr_be) >> 24) == 127;
}

// ---- engine ---------------------------------------------------------------------

typedef struct {
    int used, keyed;
    char user[VAU_ID];
    uint32_t ssrc;
    int64_t heard_ms;
    int peak; // ovl38: the peak of the last decoded frame (0..32768), for vau_speaking_levels
    OpusDecoder *dec;
    DAVEDecryptorHandle dave; // audio only (rx, identify)
    // Video has its own decryptor (video_frame). A decryptor keeps one nonce window per key: when
    // the video thread shared the audio one, a camera's frames moved that window past the
    // sender's audio nonces and every audio frame of that sender, and of the epoch, was refused
    // ("open failed" in the 5 s line, ovl19 on hardware). Separate windows cannot do that.
    DAVEDecryptorHandle vdave;
    int vkeyed;
    vau_fifo fifo;
    uint16_t seq;  // the RTP sequence number decoded last
    int seq_ok;    // seq is set
    int concealed; // frames made up since then because the queue was dry (peer_pop)
    int qmin, qwin; // the fewest frames left queued after a pop in this window, and its pops so far (peer_trim)
} peer;

typedef struct {
    int speaking;
    uint32_t ssrc;
    uint64_t ticket;
} speak_req;

// Everything below is guarded by mu. The voice thread and the engine both touch libdave.
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static OpusEncoder *enc_opus;
static int listen_fd = -1, usb_listen_fd = -1, relay_listen_fd = -1;
static pcm_clients audio_clients = PCM_CLIENTS_INIT;
#ifdef SO_NOSIGPIPE
#define RELAY_SEND_FLAGS MSG_DONTWAIT
#else
#define RELAY_SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#endif
// Framed transport stays outside raw PCM byte alignment.
static pcm_client relay_client = PCM_CLIENT_INIT;
static voice_relay_parser relay_parser, relay_sent_parser;
static unsigned relay_status_flags;
static int relay_control = -1, relay_discarding;
static uint8_t relay_tx[32768];
static size_t relay_tx_len;
static uint64_t relay_play_bytes, relay_mic_bytes;
static int64_t relay_log_ms;
static struct {
    unsigned seq;
    int input, previous_overlay, pending;
    int64_t deadline;
    const char *result;
} relay_pick;

static _Atomic int usb_client, app_client;
static _Atomic int usb_paused, remote_play_reserved;

// the connection (set by vau_attach / vau_dave_state)
static int attached, udp = -1;
// The socket failed for good (the console aborts a process's sockets when the network goes
// down): the voice thread connects afresh, which brings a new one.
static _Atomic int udp_dead;

static void udp_error(const char *what)
{
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ENOBUFS)
        return; // full or interrupted: the next one may go
    if (!udp_dead)
        LOG("voice audio: UDP %s failed (%d), the voice connection starts afresh", what, errno);
    udp_dead = 1;
}

int vau_udp_dead(void)
{
    return udp_dead;
}
static uint8_t key[32];
static uint32_t my_ssrc;
static char self_id[VAU_ID];
static DAVESessionHandle session;
static int dave_version, dave_ready, dave_dirty;
static DAVEEncryptorHandle encryptor;
static int mute = 1, deaf = 0, system_mute;
static int mic_wanted;
static int64_t app_mic_ms, mic_wanted_ms;
// The app's mic may keep sending bytes that are all zero: the PS5 hands a process that is not in
// front digital silence (HYPOTHESIS: ovl21's log has 40 frames of "peak 0" from the app behind a
// game; this mic's floor in front is a peak of about 30). Bytes alone then kept the relay's mic
// (SceShellUI, always allowed) out. app_silent: the relay's mic is used although the app's is live.
#define MIC_SILENT_MS 1500
#define MIC_SILENT_RETRY_MS 30000
static int app_silent;
static int64_t app_heard_ms, relay_heard_ms, app_silent_ms, app_silent_retry_ms;
static peer peers[MAX_PEERS];
static vh_counts media; // since vau_attach, for voice.c's watchdog (voice_health.h)

// our stream: counters never reset, so a key is never reused with a nonce
static uint16_t seq;
static uint32_t ts, counter, ka_counter;
static int64_t last_ka_ms, last_self_ms;
static int64_t rtp_next_ms;
static vau_vad vad;
static int vad_on, audio_ok; // audio_ok: the voice thread sent our SPEAKING start
static speak_req reqs[REQ_CAP];
static int req_head, req_count;
static uint64_t req_ticket, start_ticket;
static int wake_pipe[2] = {-1, -1}; // process lifetime: never closed under a waiting poll
static pthread_once_t wake_once = PTHREAD_ONCE_INIT;

// Booskazed's diagnosis in issue #9: gating on SPEAKING dropped the speech onset.
// Keep PCM, not Opus: pre-roll and pending frames must enter the encoder in order.
static int16_t pre_roll[VAU_PREROLL_FRAMES][VAU_FRAME];
static int pre_head, pre_count;
static int16_t pending_pcm[VAU_PENDING_FRAMES][VAU_FRAME];
static int pending_head, pending_count, onset_abandoned;
static int64_t speech_trip_ms, speaking_sent_ms;
static int onset_log;

// the mic (bytes from the app, 16-bit little endian mono) and playback (stereo, same format)
static int16_t mic[MIC_CAP];
static int64_t mic_last_ms; // when mic data last arrived from the app
// Counters for the 5-second stats line while in a call (where audio stops, at a glance).
static unsigned st_rx, st_nopeer, st_nokey, st_open_fail, st_decoded, st_mixed, st_out_bytes, st_mic_bytes,
    st_sent, st_seal_fail;
static unsigned st_budget_hits, st_late_ticks; // rx() left audio for the next tick; the engine ran late
// How far behind its time this tick runs (engine_main). Ticks missed while the engine was held run back to back;
// their mixes would reach the output at once and stay in the app's ring (it plays at its own clock and only empties
// when nobody talks, which in a big call is never): every hold added its length to everyone's delay. Such a tick
// still takes each speaker's frame (their queues catch up) but sends nothing; the output had its gap already.
static int64_t engine_behind_ms;
static unsigned st_stale_mixes;
// Why a voice could have a hole: packets missing in the sequence and late ones, frames made up by Opus, a
// speaker's queue that was full, and the headset's queue (ext_mu): times it ran dry, its range at a push, stretches.
static unsigned st_lost, st_late_pkts, st_concealed, st_fifo_full, st_trimmed;
static struct { unsigned dry, min, max, adjusted; int running; } st_ext = {.min = UINT_MAX};
static uint32_t st_fail_ssrc;                  // the last sender whose audio would not open
static char st_fail_user[VAU_ID];
static int st_join_logged;                     // the join line, once per vau_attach
static int64_t st_at;
static _Atomic int video_focus_ok; // video_policy.h vfocus, 0 until the app's first focused beat; stats() only names it
static struct {
    double rms_sum, rms_max;
    unsigned frames, open, peak, clipped;
    int gain;
    float threshold, agc_db;
    const char *source;
} st_mic;
static mic_agc agc;           // automatic level of the outgoing mic, per input source
static int agc_owner = -1;

static int mic_head, mic_count, mic_carry = -1, mic_skip;
static uint8_t out_buf[OUT_CAP * OUT_FRAME_BYTES];
static size_t out_len;
static headset_volume controller_volume;

// The external device (vau_ext_*). Its thread must never wait on the engine, which
// holds mu through Opus and DAVE, so the two meet only in these rings under ext_mu.
static pthread_mutex_t ext_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned ext_available; // mu: owners remain available while USB overrides them
static unsigned ext_no_mic; // mu: playback-only or failed external inputs
static unsigned ext_no_speaker; // mu: capture-only external devices
enum { ROUTE_APP = 0, ROUTE_CONTROLLER = 8 }; // External owner classes keep their existing values.
static _Atomic int output_owner, input_owner; // effective output/input, changed under mu then ext_mu
static int speaker_choice, microphone_choice, speaker_fallback, microphone_fallback;
static int output_fd = -1, input_fd = -1;
static int16_t ext_mic[MIC_CAP];
static int ext_mic_head, ext_mic_count;
static ds5_pcm_stream ext_out; // playback with a 60 ms prefill (tools/ds5-usb-bridge)

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void wake_init(void)
{
    int fds[2];
    if (pipe(fds) != 0)
        return;
    for (int i = 0; i < 2; i++) {
        int flags = fcntl(fds[i], F_GETFL, 0);
        if (flags < 0 || fcntl(fds[i], F_SETFL, flags | O_NONBLOCK) < 0 ||
            fcntl(fds[i], F_SETFD, FD_CLOEXEC) < 0) {
            close(fds[0]);
            close(fds[1]);
            return;
        }
    }
    wake_pipe[0] = fds[0];
    wake_pipe[1] = fds[1];
}

int vau_speaking_fd(void)
{
    pthread_once(&wake_once, wake_init);
    return wake_pipe[0];
}

void vau_speaking_drain(void)
{
    int fd = vau_speaking_fd();
    char bytes[64];
    ssize_t n;
    if (fd >= 0)
        do {
            n = read(fd, bytes, sizeof bytes);
        } while (n > 0 || (n < 0 && errno == EINTR));
}

static void req_push(int speaking)
{
    speak_req r = {speaking, my_ssrc, ++req_ticket};
    if (speaking)
        start_ticket = r.ticket;
    if (req_count == REQ_CAP) { // the voice thread is stuck: the newest replaces the last
        reqs[(req_head + req_count - 1) % REQ_CAP] = r;
    } else {
        reqs[(req_head + req_count) % REQ_CAP] = r;
        req_count++;
    }
    if (vau_speaking_fd() >= 0) {
        ssize_t n;
        do {
            n = write(wake_pipe[1], "s", 1);
        } while (n < 0 && errno == EINTR);
        // EAGAIN means a wake is already pending; never block the audio engine.
    }
}

static void peer_free(peer *p)
{
    if (p->dave)
        daveDecryptorDestroy(p->dave);
    if (p->vdave)
        daveDecryptorDestroy(p->vdave);
    if (p->dec)
        opus_decoder_destroy(p->dec);
    memset(p, 0, sizeof *p);
}

static void peers_clear(void)
{
    for (int i = 0; i < MAX_PEERS; i++)
        peer_free(&peers[i]);
}

// Lock held. Gives a decryptor the sender's current ratchet (a copy: ours to destroy).
static void decryptor_key(const char *user, DAVEDecryptorHandle *dec, int *keyed)
{
    if (!*dec)
        *dec = daveDecryptorCreate();
    DAVEKeyRatchetHandle r = session && dave_version > 0 ? daveSessionGetKeyRatchet(session, user) : NULL;
    if (*dec && r) {
        daveDecryptorTransitionToKeyRatchet(*dec, r);
        *keyed = 1;
    }
    if (r)
        daveKeyRatchetDestroy(r);
}

static void peer_key(peer *p)
{
    decryptor_key(p->user, &p->dave, &p->keyed);
}

// Lock held. The video decryptor (video_frame only): never the audio one, see peer.vdave.
static void peer_vkey(peer *p)
{
    decryptor_key(p->user, &p->vdave, &p->vkeyed);
}

// Lock held. The epoch moved: our encryptor and every decryptor take the new ratchets.
static void refresh_keys(void)
{
    dave_dirty = 0;
    if (encryptor) {
        DAVEKeyRatchetHandle r = session && dave_version > 0 && dave_ready
                                     ? daveSessionGetKeyRatchet(session, self_id)
                                     : NULL;
        if (r) {
            daveEncryptorSetKeyRatchet(encryptor, r);
            daveKeyRatchetDestroy(r);
        }
    }
    for (int i = 0; i < MAX_PEERS; i++) {
        if (peers[i].used && peers[i].dave) {
            peers[i].keyed = 0;
            peer_key(&peers[i]);
        }
        if (peers[i].used && peers[i].vdave) {
            peers[i].vkeyed = 0;
            peer_vkey(&peers[i]);
        }
    }
}

static peer *peer_by_ssrc(uint32_t ssrc)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (peers[i].used && peers[i].ssrc == ssrc)
            return &peers[i];
    return NULL;
}

static void mic_push(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (mic_carry < 0) {
            mic_carry = b[i];
            continue;
        }
        mic_last_ms = now_ms();
        mic[(mic_head + mic_count) % MIC_CAP] = (int16_t)(uint16_t)(mic_carry | b[i] << 8);
        mic_carry = -1;
        if (mic_count < MIC_CAP)
            mic_count++;
        else
            mic_head = (mic_head + 1) % MIC_CAP;
    }
}

static void external_select(void);
static void mic_state_reset(void);

static void mic_wanted_update(void)
{
    int wanted = attached && !mute && !system_mute && !deaf;
    if (wanted && !mic_wanted) mic_wanted_ms = now_ms();
    mic_wanted = wanted;
}

static int pcm_heard(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (b[i])
            return 1;
    return 0;
}

static int app_mic_live(void)
{
    if (app_silent)
        return 0;
    int64_t now = now_ms();
    return audio_clients.app.fd >= 0 &&
           ((app_mic_ms && now - app_mic_ms < 500) ||
            (mic_wanted && now - mic_wanted_ms < 1000));
}

// mu held, once a tick. Looks at the samples only, never at the app's focus. Back to the app when
// its mic has sound and the relay's has none; otherwise whichever works stays (no switching back
// and forth), and nothing here opens or closes the app's own mic.
static void mic_silence_check(void)
{
    if (relay_client.fd < 0 || (relay_status_flags & 4) || audio_clients.app.fd < 0) {
        app_silent = 0;
        return;
    }
    const int64_t now = now_ms(), since = now - MIC_SILENT_MS;
    if (!mic_wanted || input_owner != ROUTE_APP || mic_wanted_ms > since)
        return;
    if (!app_silent) {
        if (input_fd == audio_clients.app.fd && now - app_mic_ms < 500 && app_heard_ms < since &&
            now >= app_silent_retry_ms) {
            app_silent = 1;
            app_silent_ms = now;
            LOG("voice mic: the app's mic gives only digital silence, using the relay's");
        }
    } else if (now - app_heard_ms < 200 && relay_heard_ms < since && app_silent_ms < since) {
        app_silent = 0;
        app_silent_retry_ms = now + MIC_SILENT_RETRY_MS;
        LOG("voice mic: the app's mic has sound again and the relay's has none, using the app's");
    }
}

static void client_discard(pcm_client *socket)
{
    if (socket == &audio_clients.app && socket->fd >= 0) { // unselected, but is there a voice in it?
        uint8_t peek[4096];
        const ssize_t n = recv(socket->fd, peek, sizeof peek, MSG_PEEK | MSG_DONTWAIT);
        if (n > 0 && pcm_heard(peek, (size_t)n))
            app_heard_ms = now_ms();
    }
    if (pcm_clients_discard(socket) && socket == &audio_clients.app)
        app_mic_ms = now_ms();
}

static pcm_client *route_client_dir(int owner, int input)
{
    return owner == ROUTE_APP ? (relay_client.fd >= 0 && (!input || (!app_mic_live() && !(relay_status_flags & 4)))
                                ? &relay_client : &audio_clients.app)
           : owner == ROUTE_CONTROLLER ? &audio_clients.controller : NULL;
}

static pcm_client *route_client(int owner) { return route_client_dir(owner, 0); }

static void relay_pick_finish(int ok, const char *reason)
{
    if (!relay_pick.pending) return;
    if (ok && now_ms() >= relay_pick.deadline) { ok = 0; reason = "timeout"; }
    relay_pick.pending = 0;
    relay_pick.result = ok ? "ok" : "failed";
    if (ok) prefs_set(relay_pick.input ? "microphone" : "speaker", 1);
    else prefs_set("overlay", relay_pick.previous_overlay);
    LOG("voice relay: pick %u %s %s (%s)", relay_pick.seq,
        relay_pick.input ? "input" : "output", relay_pick.result, reason);
}

static void relay_drop(void)
{
    if (relay_client.fd >= 0) {
        close(relay_client.fd);
        LOG("voice relay: disconnected");
    }
    relay_client = (pcm_client)PCM_CLIENT_INIT;
    relay_parser = (voice_relay_parser){0};
    relay_sent_parser = (voice_relay_parser){0};
    relay_status_flags = 0;
    relay_tx_len = 0;
    relay_control = -1;
    if (!relay_discarding) external_select();
}

static int relay_queue(uint8_t type, uint8_t flags, const void *payload, unsigned n)
{
    if (relay_client.fd < 0) return 0;
    // Never drop a partially sent frame: reconnect if the bounded wire queue fills.
    if (n > VOICE_RELAY_MAX || n + 4 > sizeof relay_tx - relay_tx_len) { relay_drop(); return 0; }
    voice_relay_header(relay_tx + relay_tx_len, type, flags, n);
    if (n) memcpy(relay_tx + relay_tx_len + 4, payload, n);
    relay_tx_len += n + 4;
    return 1;
}

static int relay_sent(void *context, uint8_t type, uint8_t flags, const uint8_t *data, unsigned n)
{
    (void)context; (void)flags; (void)data;
    if (type == 'P') relay_play_bytes += n;
    else if (type == 'C') LOG("voice relay: C sent play=%d mic=%d personal=%d padspk=%d", flags & 1, !!(flags & 2),
                              !!(flags & AUDIO_RELAY_PERSONAL), !!(flags & AUDIO_RELAY_PADSPK));
    return 1;
}

static void relay_flush(void)
{
    while (relay_client.fd >= 0 && relay_tx_len) {
        ssize_t n = send(relay_client.fd, relay_tx, relay_tx_len, RELAY_SEND_FLAGS);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) { relay_drop(); return; }
        voice_relay_feed(&relay_sent_parser, relay_tx, (size_t)n, relay_sent, NULL);
        memmove(relay_tx, relay_tx + n, relay_tx_len - (size_t)n);
        relay_tx_len -= (size_t)n;
    }
}

// Owner changes discard queued old playback. A frame already started on the wire
// must finish before a new C, otherwise the receiver would lose framing.
static void relay_output_reset(void)
{
    unsigned keep = 0;
    if (relay_sent_parser.used) {
        uint8_t header[4];
        memcpy(header, relay_sent_parser.header, 4);
        if (relay_sent_parser.used < 4)
            memcpy(header + relay_sent_parser.used, relay_tx, 4 - relay_sent_parser.used);
        keep = 4 + (header[2] | (unsigned)header[3] << 8) - relay_sent_parser.used;
    }
    relay_tx_len = keep;
    relay_control = -1;
}

static void relay_controls(void)
{
    if (relay_client.fd < 0) return;
    int flags = (attached && !deaf && output_owner == ROUTE_APP && output_fd == relay_client.fd ? 1 : 0)
              | (attached && !mute && !system_mute && !deaf && input_owner == ROUTE_APP && input_fd == relay_client.fd ? 2 : 0)
              // bit 2: PERSONAL port, bits 2+3: PADSPK (Call output, audio_route.h), else MAIN
              | audio_route_relay_flags(prefs_get("audio_out_device"), prefs_get("speaker"),
                                        prefs_get("discord_audio_target"));
    if (relay_control != flags && relay_queue('C', (uint8_t)flags, NULL, 0)) {
        relay_control = flags;
    }
}

static int relay_frame(void *context, uint8_t type, uint8_t flags, const uint8_t *data, unsigned n)
{
    (void)context;
    if (type == 'S') {
        if (n) return 0;
        relay_status_flags = flags;
        LOG("voice relay: S out=%d in=%d mic_unavailable=%d", flags & 1, !!(flags & 2), !!(flags & 4));
    } else if (type == 'M') {
        if (n & 1) return 0;
        relay_mic_bytes += n;
        if (pcm_heard(data, n))
            relay_heard_ms = now_ms();
        if (!relay_discarding && input_owner == ROUTE_APP && input_fd == relay_client.fd) {
            mic_push(data, n);
            st_mic_bytes += n;
        }
    }
    return 1;
}

static void relay_read(void)
{
    uint8_t bytes[4096];
    for (int i = 0; i < 16 && relay_client.fd >= 0; ++i) {
        ssize_t n = recv(relay_client.fd, bytes, sizeof bytes, MSG_DONTWAIT);
        if (n > 0) {
            if (!voice_relay_feed(&relay_parser, bytes, (size_t)n, relay_frame, NULL)) { relay_drop(); break; }
        } else if (n < 0 && errno == EINTR) continue;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        else { relay_drop(); break; }
        if (i == 15 && relay_discarding) relay_drop();
    }
}

// Engine mutex held. Call intent survives voice reconnects; reset only after leaving.
static unsigned relay_call_active;
static int relay_call_notified, relay_call_seen;
static int64_t relay_call_deadline, relay_next_check;
static void relay_notice_tick(unsigned call, int64_t now)
{
    if (!call) { relay_call_active = relay_call_notified = relay_call_seen = 0; relay_next_check = 0; return; }
    if (relay_call_active != call) {
        relay_call_active = call;
        relay_call_notified = relay_call_seen = 0;
        relay_call_deadline = now + 90000;
        relay_next_check = 0;
    }
    if (relay_client.fd >= 0) relay_call_seen = 1;
    // The relay connected, or already warned: nothing to check. Otherwise overlay_state() reads
    // files, so look at most once a second (this runs on the audio engine thread).
    if (relay_call_seen || relay_call_notified || (output_owner != ROUTE_APP && input_owner != ROUTE_APP) ||
        now < relay_next_check) return;
    relay_next_check = now + 1000;
    const char *state = overlay_state();
    // "stopped" also shows while the overlay is still loading: only the deadline covers it.
    if (!strcmp(state, "failed") || !strcmp(state, "error") || !strcmp(state, "off") ||
        (!relay_call_seen && now >= relay_call_deadline)) {
        relay_call_notified = 1;
        notify_call_audio();
    }
}

static void relay_tick(void)
{
    const int64_t now = now_ms();
    if (relay_pick.pending) {
        // ponytail: deadline only; "stopped" shows up between reload and launch and
        // when a slow worker passes the 20 s "starting" window, so it is no failure signal.
        if (now >= relay_pick.deadline) relay_pick_finish(0, "timeout");
        else if (!strcmp(overlay_state(), "off")) relay_pick_finish(0, "overlay off");
    }
    relay_controls();
    relay_flush();
    if (relay_client.fd >= 0 && relay_control > 0 && now - relay_log_ms >= 5000) {
        LOG("voice relay: playback=%llu mic=%llu bytes/5s", (unsigned long long)relay_play_bytes,
            (unsigned long long)relay_mic_bytes);
        relay_play_bytes = relay_mic_bytes = 0;
        relay_log_ms = now;
    }
}

// mu and ext_mu held; only the selected input's state is reset.
static void client_buffers_reset(void)
{
    int stop = vad_on || audio_ok || start_ticket || req_count;
    mic_state_reset();
    mic_last_ms = 0;
    ext_mic_head = ext_mic_count = 0;
    if (stop)
        req_push(0);
}

// mu and ext_mu held; per-socket stereo alignment survives output switches.
static void external_buffers_reset(void)
{
    pcm_client *socket = route_client(output_owner);
    out_len = socket ? pcm_clients_playback_padding(socket) : 0;
    memset(out_buf, 0, out_len);
    memset(&ext_out, 0, sizeof ext_out);
    st_ext.running = 0;
    relay_output_reset();
    controller_volume = (headset_volume){0};
}

static void client_flags(void)
{
    usb_client = audio_clients.controller.fd >= 0;
    app_client = audio_clients.app.fd >= 0;
}

static void client_drop_role(int usb)
{
    pcm_clients_drop(&audio_clients, usb);
    if (!usb) app_mic_ms = 0;
    client_flags();
    external_select();
}

static void client_drop(void)
{
    client_drop_role(audio_clients.controller.fd >= 0);
}

// A new connection first sends the core key (core_key.h); until then it is only a
// candidate, and the app on the link keeps it. One candidate at a time, 2 s to show it.
static int pending_fd = -1, pending_usb;
static char pending_key[CORE_KEY_LEN];
static size_t pending_len;
static int64_t pending_ms;

static void pending_drop(void)
{
    if (pending_fd >= 0)
        close(pending_fd);
    pending_fd = -1;
    pending_len = 0;
}

static void check_pending(void)
{
    if (pending_fd < 0)
        return;
    ssize_t r = recv(pending_fd, pending_key + pending_len, sizeof pending_key - pending_len, MSG_DONTWAIT);
    if (r > 0)
        pending_len += (size_t)r;
    else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
        pending_drop();
        return;
    }
    if (pending_len < sizeof pending_key) {
        if (now_ms() - pending_ms > 2000) {
            LOG("voice audio: refused a connection that sent no key");
            pending_drop();
        }
        return;
    }
    if (!core_key_ok(pending_key, pending_len)) {
        LOG("voice audio: refused a connection with the wrong key");
        pending_drop();
        return;
    }
    if (pending_usb == 2) {
        int one = 1;
#ifdef SO_NOSIGPIPE
        if (setsockopt(pending_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) != 0) { pending_drop(); return; }
#endif
        if (relay_client.fd >= 0 || send(pending_fd, "OK", 2, RELAY_SEND_FLAGS) != 2) {
            pending_drop(); return;
        }
        setsockopt(pending_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        relay_client.fd = pending_fd;
        pending_fd = -1; pending_len = 0;
        relay_control = -1;
        relay_log_ms = now_ms();
        relay_play_bytes = relay_mic_bytes = 0;
        LOG("voice relay: connected");
        relay_pick_finish(1, "connected");
        external_select();
        relay_controls();
        relay_flush();
        return;
    }
    if (pending_usb) {
        // parked: enable cv_usb_audio_enabled() before admitting USB bridge clients.
        int busy = !cv_usb_audio_enabled() || (audio_clients.controller.fd >= 0) || vau_usb_blocked();
#ifdef __PROSPERO__
        busy = busy || bc_holds_controller();
#endif
        /* Acknowledgement gates USB takeover in the client. Existing app
         * clients on 9042 retain their original key-then-PCM protocol. */
        if (busy || send(pending_fd, "OK", 2, MSG_DONTWAIT | MSG_NOSIGNAL) != 2) {
            LOG("voice audio: USB PCM unavailable");
            pending_drop();
            return;
        }
    }
    int one = 1;
    setsockopt(pending_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (pcm_clients_take(&audio_clients, pending_fd, pending_usb) < 0) {
        pending_drop();
        return;
    }
    if (!pending_usb) app_mic_ms = app_silent = app_silent_retry_ms = 0; // a new call: the app's mic first
    client_flags();
    external_select();
    pending_fd = -1;
    pending_len = 0;
    LOG("voice audio: %s PCM connected", pending_usb ? "USB" : "app");
}

static void accept_client(void)
{
    if (pending_fd >= 0)
        return;
    /* Relay, then USB, then app; all IPv4 loopback-only and key-authenticated. */
    for (int role = 2; role >= 0; --role) {
        int listener = role == 2 ? relay_listen_fd : role ? usb_listen_fd : listen_fd;
        if (listener < 0)
            continue;
        struct sockaddr_in a;
        socklen_t l = sizeof a;
        int fd = accept(listener, (struct sockaddr *)&a, &l);
        if (fd < 0)
            continue;
        if (!vau_loopback(a.sin_addr.s_addr)) {
            close(fd);
            continue;
        }
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
            close(fd);
            continue;
        }
        pending_fd = fd;
        pending_usb = role;
        pending_ms = now_ms();
        return;
    }
}

static void read_mic(void)
{
    uint8_t buf[4096];
    for (int usb = 0; usb < 2; ++usb) {
        pcm_client *socket = pcm_clients_socket(&audio_clients, usb);
        if (socket != route_client_dir(input_owner, 1)) {
            socket->mic_stale = 1;
            client_discard(socket);
            client_flags();
            external_select();
            continue;
        }
        for (int i = 0; i < 8 && socket->fd >= 0; ++i) {
            ssize_t r = recv(socket->fd, buf, sizeof buf, MSG_DONTWAIT);
            if (r > 0) {
                if (!usb) {
                    app_mic_ms = now_ms();
                    if (pcm_heard(buf, (size_t)r))
                        app_heard_ms = app_mic_ms;
                }
                socket->mic_phase ^= (unsigned)(r & 1);
                size_t skip = mic_skip ? 1u : 0u;
                mic_skip = 0;
                mic_push(buf + skip, (size_t)r - skip);
                st_mic_bytes += (unsigned)((size_t)r - skip);
            } else if (r < 0 && errno == EINTR)
                continue;
            else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                LOG("voice audio: %s disconnected", usb ? "USB" : "app");
                client_drop_role(usb);
                break;
            } else
                break;
        }
    }
}

static void out_flush(void)
{
    pcm_client *socket = route_client(output_owner);
    if (socket == &relay_client) {
        while (out_len) {
            unsigned n = out_len > VOICE_RELAY_MAX ? VOICE_RELAY_MAX : (unsigned)out_len;
            if (!relay_queue('P', 0, out_buf, n)) break;
            st_out_bytes += n;
            memmove(out_buf, out_buf + n, out_len - n); out_len -= n;
        }
        relay_flush();
        return;
    }
    while (socket && socket->fd >= 0 && out_len) {
        ssize_t w = send(socket->fd, out_buf, out_len, MSG_DONTWAIT);
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            LOG("voice audio: playback send failed (%d)", errno);
            client_drop_role(output_owner == ROUTE_CONTROLLER);
            return;
        }
        st_out_bytes += (unsigned)w;
        pcm_clients_sent(socket, (size_t)w);
        memmove(out_buf, out_buf + w, out_len - (size_t)w);
        out_len -= (size_t)w;
    }
}

static void out_push(const int16_t *stereo)
{
    if (out_len + OUT_FRAME_BYTES > sizeof out_buf) { // behind: the oldest frame goes
        memmove(out_buf, out_buf + OUT_FRAME_BYTES, out_len - OUT_FRAME_BYTES);
        out_len -= OUT_FRAME_BYTES;
    }
    memcpy(out_buf + out_len, stereo, OUT_FRAME_BYTES);
    out_len += OUT_FRAME_BYTES;
}

// Sends one Opus frame as a UDP packet. Nothing goes out while DAVE is up but not ready.
static int send_opus(const uint8_t *opus, size_t n)
{
    if (udp < 0 || (dave_version > 0 && (!encryptor || !dave_ready)))
        return 0;
    uint8_t pkt[VAU_MAX_PKT];
    size_t len = vau_build_packet(dave_version > 0 ? encryptor : NULL, key, my_ssrc, seq, ts, counter, opus, n,
                                  pkt, sizeof pkt);
    if (!len) {
        st_seal_fail++;
        return 0;
    }
    counter++;
    seq++;
    ts += VAU_FRAME;
    if (!rtp_next_ms)
        rtp_next_ms = now_ms();
    rtp_next_ms += TICK_MS;
    if (send(udp, pkt, len, 0) < 0) {
        udp_error("send");
        return 0;
    }
    st_sent++;
    last_self_ms = now_ms();
    return 1;
}

static void onset_clear(void)
{
    pending_head = pending_count = pre_head = pre_count = 0;
    start_ticket = 0;
    onset_log = 0;
}

static void mic_state_reset(void)
{
    onset_clear();
    vad.hang = vad_on = audio_ok = onset_abandoned = 0;
    req_head = req_count = 0;
    mic_head = mic_count = 0;
    mic_carry = -1;
    pcm_client *socket = route_client_dir(input_owner, 1);
    mic_skip = socket ? (int)socket->mic_phase : 0;
    vau_speaking_drain();
}

// Speech over: five silence frames (sent as they are), then SPEAKING off.
static void speak_stop(void)
{
    static const uint8_t silence[3] = {0xf8, 0xff, 0xfe};
    vad_on = 0;
    if (audio_ok)
        for (int i = 0; i < 5; i++)
            send_opus(silence, sizeof silence);
    audio_ok = 0;
    onset_clear();
    req_push(0);
}

static void pending_expire(void)
{
    if (vad_on && !audio_ok && now_ms() - speech_trip_ms >= VAU_SPEAK_WAIT_MS) {
        LOG("voice audio: onset abandoned, SPEAKING not sent within %d ms", VAU_SPEAK_WAIT_MS);
        speak_stop();
        onset_abandoned = 1; // Wait for this utterance to end; do not log/retry every tick.
    }
}

static void pending_push(const int16_t *pcm)
{
    // Preserve the onset if the sender stalls; newer frames beyond the bound go.
    if (pending_count == VAU_PENDING_FRAMES)
        return;
    memcpy(pending_pcm[(pending_head + pending_count) % VAU_PENDING_FRAMES], pcm,
           sizeof pending_pcm[0]);
    pending_count++;
}

static void pending_flush(uint8_t *scratch)
{
    if (!attached || mute || system_mute || deaf || !audio_ok || !enc_opus || udp_dead ||
        (dave_version > 0 && (!encryptor || !dave_ready)))
        return;
    while (pending_count) {
        int n = opus_encode(enc_opus, pending_pcm[pending_head], VAU_FRAME, scratch, VAU_MAX_PKT);
        pending_head = (pending_head + 1) % VAU_PENDING_FRAMES;
        pending_count--;
        if (n > 0 && send_opus(scratch, (size_t)n) && onset_log) {
            LOG("voice audio: onset VAD->SPEAKING %lld ms, VAD->first audio %lld ms",
                (long long)(speaking_sent_ms - speech_trip_ms),
                (long long)(now_ms() - speech_trip_ms));
            onset_log = 0; // One timing line per speech start, never per packet.
        }
        if (udp_dead)
            break;
    }
}

// One 20 ms mic frame. The VAD decides; SPEAKING goes out before the first audio.
// The input volume (prefs mic_gain) comes first, so the VAD hears what the call will.
static void mic_process(const int16_t *in, uint8_t *scratch, int captured)
{
    int16_t pcm[VAU_FRAME];
    int gain = prefs_get("mic_gain"); // 5 = as captured
    int sensitivity = prefs_get("mic_sensitivity");
    vad.threshold = RMS_THRESHOLD * powf(10.0f, -(sensitivity - 5) * 2.0f / 20.0f);
    int64_t energy = 0;
    unsigned peak = 0, clipped = 0;
    for (int i = 0; i < VAU_FRAME; i++) {
        int raw = in[i];
        energy += (int64_t)raw * raw;
        unsigned abs_raw = (unsigned)(raw < 0 ? -raw : raw);
        if (abs_raw > peak)
            peak = abs_raw;
        int v = raw * gain / 5;
        clipped += v > 32767 || v < -32768;
        pcm[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    int sp = vau_vad_frame(&vad, pcm, VAU_FRAME);
    // The VAD heard the mic as set; the call gets it at a normal speaking level. A new
    // source starts from unity (an AirPods mic is ~10 dB quieter than a wired one).
    if (agc_owner != input_owner) {
        agc = (mic_agc){0};
        agc_owner = input_owner;
    }
    const float agc_db = prefs_get("mic_agc") ? mic_agc_apply(&agc, pcm, VAU_FRAME, sp, 3.0f * vad.threshold) : 0.0f;
    if (attached && captured) {
        double rms = sqrt((double)energy / VAU_FRAME);
        st_mic.rms_sum += rms;
        if (rms > st_mic.rms_max)
            st_mic.rms_max = rms;
        if (peak > st_mic.peak)
            st_mic.peak = peak;
        st_mic.clipped += clipped;
        st_mic.frames++;
        st_mic.open += sp != 0;
        st_mic.gain = gain;
        st_mic.threshold = vad.threshold;
        st_mic.agc_db = agc_db;
        st_mic.source = input_owner == ROUTE_CONTROLLER ? "controller_usb"
                        : input_owner == VAU_EXT_USB ? "usb_headset"
                        : input_owner == VAU_EXT_BT ? "bt"
                        : input_owner == VAU_EXT_REMOTE_PLAY ? "remote_play" : "app";
    }
    pending_expire();
    if (onset_abandoned) {
        if (sp)
            return;
        onset_abandoned = 0;
    }
    if (sp && !vad_on) {
        vad_on = 1;
        audio_ok = 0;
        speech_trip_ms = now_ms();
        onset_log = 1;
        // Advance over the pause once, using capture time, not the delayed send time.
        // All pre-roll, queued and live frames then get consecutive RTP timestamps.
        int64_t first_ms = speech_trip_ms - pre_count * TICK_MS;
        if (!rtp_next_ms)
            rtp_next_ms = first_ms;
        else if (first_ms > rtp_next_ms) {
            uint32_t frames = (uint32_t)((first_ms - rtp_next_ms) / TICK_MS);
            ts += frames * VAU_FRAME;
            rtp_next_ms += (int64_t)frames * TICK_MS;
        }
        for (int i = 0; i < pre_count; i++)
            pending_push(pre_roll[(pre_head + i) % VAU_PREROLL_FRAMES]);
        pre_head = pre_count = 0;
        req_push(1);
    }
    if (!sp) {
        if (vad_on)
            speak_stop();
        if (pre_count == VAU_PREROLL_FRAMES) {
            pre_head = (pre_head + 1) % VAU_PREROLL_FRAMES;
            pre_count--;
        }
        memcpy(pre_roll[(pre_head + pre_count) % VAU_PREROLL_FRAMES], pcm, sizeof pcm);
        pre_count++;
        return;
    }
    pending_push(pcm); // Includes the triggering frame, even while SPEAKING is in flight.
    pending_flush(scratch);
}

static void mic_frame(const int16_t *in, uint8_t *scratch)
{
    mic_process(in, scratch, 1);
}

static void tx(void)
{
    if (mute || system_mute || deaf) { // muted, or deafened (which implies muted, as in Discord): drop the mic
        if (vad_on)
            speak_stop();
        onset_clear();
        vad.hang = onset_abandoned = 0;
        mic_count = 0;
        return;
    }
    uint8_t scratch[VAU_MAX_PKT];
    pending_expire();
    pending_flush(scratch);
    int16_t f[VAU_FRAME];
    if (mic_count > MIC_LAG_FRAMES * VAU_FRAME) { // fell behind: the oldest audio goes, not the delay
        int drop = mic_count - 2 * VAU_FRAME;
        mic_head = (mic_head + drop) % MIC_CAP;
        mic_count -= drop;
    }
    for (int k = 0; k < 2 && mic_count >= VAU_FRAME; k++) {
        for (int i = 0; i < VAU_FRAME; i++)
            f[i] = mic[(mic_head + i) % MIC_CAP];
        mic_head = (mic_head + VAU_FRAME) % MIC_CAP;
        mic_count -= VAU_FRAME;
        mic_frame(f, scratch);
    }
    // The app sends 5 ms grains, so a tick often finds a little under a frame: wait for it.
    // Only a real gap (the app stopped sending) is filled with silence, so the hang time runs out.
    if (mic_count < VAU_FRAME && (vad_on || onset_abandoned) && now_ms() - mic_last_ms > MIC_GAP_MS) {
        memset(f, 0, sizeof f);
        mic_process(f, scratch, 0);
    }
}

// One line each time a table gets another tenth fuller than it ever was: a ceiling is named before it bites.
static void limits_note(const char *what, int used, int cap, int *seen)
{
    const int tenth = vh_tenth(used, cap);
    if (tenth > *seen) {
        LOG("voice limits: %s %d of %d (%d0 %%)%s", what, used, cap, tenth,
            tenth == 10 ? ", FULL: further ones are ignored, the rest keep working" : "");
        *seen = tenth;
    }
}

static int vmap_used(void);

static void limits_tick(void)
{
    static int seen_peers, seen_dec, seen_vmap;
    int users = 0, decoders = 0;
    for (int i = 0; i < MAX_PEERS; i++) {
        users += peers[i].used;
        decoders += peers[i].dec != NULL;
    }
    limits_note("people", users, MAX_PEERS, &seen_peers);
    limits_note("audio decoders", decoders, MAX_PEERS, &seen_dec);
    limits_note("video ssrcs", vmap_used(), VMAP_MAX, &seen_vmap);
}

// Every 5 s in a call: where audio stops, at a glance.
static void stats(int64_t now)
{
    if (now - st_at < 5000)
        return;
    limits_tick();
    if (st_at) {
        LOG("voice audio: 5 s rx %u (no peer %u, no key %u, open failed %u) decoded %u mixed %u to app %u B, "
            "mic %u B, sent %u (seal failed %u)%s", st_rx, st_nopeer, st_nokey, st_open_fail, st_decoded, st_mixed,
            st_out_bytes, st_mic_bytes, st_sent, st_seal_fail,
            atomic_load(&video_focus_ok) ? "" : ", app not on screen"); // the log only: audio ignores focus
        if (st_open_fail) // whose audio is refused: the stats line alone could not tell
            LOG("voice audio: 5 s open failed: last ssrc %u user %s, DAVE v%d", st_fail_ssrc,
                st_fail_user[0] ? st_fail_user : "?", dave_version);
        pthread_mutex_lock(&ext_mu);
        const unsigned dry = st_ext.dry, lo = st_ext.min, hi = st_ext.max, adjusted = st_ext.adjusted;
        st_ext.dry = st_ext.max = st_ext.adjusted = 0;
        st_ext.min = UINT_MAX;
        pthread_mutex_unlock(&ext_mu);
        if (st_lost || st_late_pkts || st_concealed || st_fifo_full || st_trimmed || hi || dry)
            LOG("voice audio: 5 s lost %u late %u concealed %u queue full %u trimmed %u; headset queue ran dry %u times, "
                "%.1f to %.1f ms, adjusted %u times", st_lost, st_late_pkts, st_concealed, st_fifo_full, st_trimmed, dry,
                lo == UINT_MAX ? 0 : lo / 48.0, hi / 48.0, adjusted);
        if (st_budget_hits || st_late_ticks)
            LOG("voice audio: 5 s mixer budget hit %u times (%d audio packets per %d ms tick), %u late ticks, "
                "%u late mixes dropped",
                st_budget_hits, RX_AUDIO_BUDGET, TICK_MS, st_late_ticks, st_stale_mixes);
    }
    if (attached && !st_join_logged && st_at) { // once per connection, at the first 5 s mark after joining
        int users = 0, mapped = 0;
        for (int i = 0; i < MAX_PEERS; i++) {
            users += peers[i].used;
            mapped += peers[i].used && peers[i].ssrc;
        }
        LOG("voice audio: joined with %d other users (%d with a known ssrc), DAVE v%d; mixer budget %d audio "
            "packets per %d ms tick (%d speakers at 50 pps), %d decoders, %d frames (%d ms) per speaker",
            users, mapped, dave_version, RX_AUDIO_BUDGET, TICK_MS, RX_AUDIO_BUDGET * TICK_MS / 20, MAX_PEERS,
            VAU_FIFO, VAU_FIFO * 20);
        st_join_logged = 1;
    }
    st_rx = st_nopeer = st_nokey = st_open_fail = st_decoded = st_mixed = st_out_bytes = st_mic_bytes = st_sent = 0;
    st_seal_fail = st_budget_hits = st_late_ticks = st_stale_mixes = 0;
    st_lost = st_late_pkts = st_concealed = st_fifo_full = st_trimmed = 0;
    if (attached && st_mic.frames)
        LOG("voice mic: 5 s raw RMS mean %.1f max %.1f peak %u, clipped %u, gate %u/%u, threshold %.1f gain %d agc %+.1f dB source %s",
            st_mic.rms_sum / st_mic.frames, st_mic.rms_max, st_mic.peak, st_mic.clipped,
            st_mic.open, st_mic.frames, st_mic.threshold, st_mic.gain, st_mic.agc_db, st_mic.source);
    memset(&st_mic, 0, sizeof st_mic);
    st_at = now;
}

// Audio from an ssrc nobody announced (op 5 only comes when someone starts speaking, so
// whoever was already talking when we joined stays unknown). Each sender's DAVE key opens
// only their own frames, so try the users still without an ssrc; without DAVE, the only
// such user is it. Fills opus/len on a match. Only RTP audio (payload type 120) is tried.
static peer *identify(uint32_t ssrc, const uint8_t *pkt, size_t n, uint8_t *opus, size_t cap, size_t *len)
{
    if (n < 12 || (pkt[1] & 0x7f) != 0x78)
        return NULL;
    peer *only = NULL;
    int unmapped = 0;
    for (int i = 0; i < MAX_PEERS; i++) {
        peer *p = &peers[i];
        if (!p->used || p->ssrc)
            continue;
        unmapped++;
        only = p;
        if (dave_version <= 0)
            continue;
        if (!p->keyed)
            peer_key(p);
        if (p->keyed && (*len = vau_open_packet(p->dave, key, pkt, n, opus, cap, NULL)) > 0) {
            p->ssrc = ssrc;
            LOG("voice audio: matched an unannounced sender by their DAVE key");
            return p;
        }
    }
    if (dave_version <= 0 && unmapped == 1 && (*len = vau_open_packet(NULL, key, pkt, n, opus, cap, NULL)) > 0) {
        only->ssrc = ssrc;
        return only;
    }
    static uint32_t logged;
    if (ssrc != logged) { // once per sender: why their audio is still unmatched
        int keyed = 0;
        for (int i = 0; i < MAX_PEERS; i++)
            keyed += peers[i].used && !peers[i].ssrc && peers[i].keyed;
        LOG("voice audio: ssrc %u unmatched: %d users without ssrc, %d keyed, DAVE v%d, %zu bytes", ssrc,
            unmapped, keyed, dave_version, n);
        logged = ssrc;
    }
    return NULL;
}

// ---- video receive (voice_video.h) ------------------------------------------------
// The pure part is compiled into this file, so the core needs no Makefile change.
#include "video_rtp.c"
#include "video_dump.c" // the debug dump of decrypted units (video_dump.h), same build note
#include "video_au_queue.h" // units forwarded to the app's hardware decoder (prefs video_hwdec)

#define VQ_SLOTS 1024        // queued datagrams between rx() and the video thread (~1.5 MB)
#define VQ_PKT 1500
#define VQ_BATCH 64
#define VRX_CALL VDEC_CAMERAS // streams of the call reassembled at once (each ~0.7 MB of reorder slots)
#define VRX_MAX (VRX_CALL + 1) // and the watched Go Live's, the last entry
#define STREAM_SSRC 0x80000000u // flipped in the Go Live server's SSRCs: both servers number their own
#define VIDEO_PER_TICK 2048  // video datagrams rx() moves per 20 ms tick, outside the audio 64


typedef struct {
    char user[VAU_ID];
    uint32_t ssrc;   // media SSRC
    uint32_t rtx;    // its RTX SSRC, 0 none
    unsigned frames, keyframes;
    // copied from the video thread's stream (vau_video_counters)
    unsigned packets, decrypted, keyframes_decrypted, decrypt_failures, invalid_nonce, dropped_before_key;
    char last_error[VAU_VIDEO_ERR];
    // Phase 2a decode (prefs video_decode), same copy
    unsigned decoded, keyframes_decoded, decode_errors, decode_before_key, dropped_overload;
    unsigned decode_us_last, decode_us_max, decode_timed, width, height;
    uint64_t decode_us_total;
    char decode_error[VAU_VIDEO_ERR];
} vmap_entry;
typedef struct {
    uint16_t len;
    uint8_t stream; // from the watched Go Live's server, not the call's
    uint8_t b[VQ_PKT];
} vq_pkt;

// The watched Go Live (voice_video.h). mu, except key_vq and gen (vq_mu, for the video thread).
static struct {
    int on, fd;
    uint8_t key[32];
    uint32_t counter, self_ssrc, audio_ssrc;
    char streamer[VAU_ID], user[VAU_ID]; // user: "0<streamer>", the id its pictures go by
    int dave_version;                    // -1 not known yet: nothing is opened
    DAVEDecryptorHandle vdave, adave;
    int vkeyed, akeyed, plain_logged;
    OpusDecoder *dec;
    vau_fifo fifo;
    unsigned packets, audio;
    char state[12], error[96];           // vau_stream_note
} vst = {.fd = -1, .dave_version = -1};
static uint8_t vst_key_vq[32];
static unsigned vst_gen;
static void (*_Atomic stream_view_hook)(const char *);
static const vau_video_source *_Atomic video_source;

// vq_mu guards the queue, the map, the key copy and the generation. Order: mu, then vq_mu;
// the video thread never takes mu while holding vq_mu.
static pthread_mutex_t vq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vq_cv = PTHREAD_COND_INITIALIZER;
static vq_pkt *vq;
static unsigned vq_head, vq_count, vq_gen;
static uint8_t vq_key[32];
static uint32_t vq_self_ssrc;
static vmap_entry vmap[VMAP_MAX];
static unsigned st_vq_in, st_vq_full, st_vq_off; // _off: came although video is off (op 15 should stop them)
static int video_on; // mu: this connection negotiated video receive
static _Atomic int video_mode_now = VMODE_DEFAULT; // video_policy.h; vau_video_set_mode (the voice thread)
// App focus (video_policy.h vfocus): video runs only while the app says it is on screen.
static _Atomic int video_focus_bypass; // host tests (DCORD_VIDEO_DECODE_TEST / DCORD_VIDEO_FOCUS_BYPASS)
static _Atomic int video_focus_event;  // the last transition, logged by the video thread
static vfocus_core video_focus;        // vq_mu
static vlive_set video_live;           // vq_mu: whose cameras are taken (video_live.h)
static unsigned video_live_gen;        // vq_mu: grows when that changes; the video thread follows
static unsigned st_vq_idle;            // vq_mu: packets of cameras whose turn it is not, dropped unread
static int video_off_now(void)
{
    return atomic_load(&video_mode_now) == VMODE_OFF ||
           (!atomic_load(&video_focus_ok) && !atomic_load(&video_focus_bypass));
}
static pthread_once_t video_once = PTHREAD_ONCE_INIT;
static int video_thread_ok;

// vq_mu held.
static vmap_entry *vmap_find(uint32_t ssrc, int *is_rtx)
{
    for (int i = 0; ssrc && i < VMAP_MAX; i++) {
        if (vmap[i].ssrc == ssrc) {
            *is_rtx = 0;
            return &vmap[i];
        }
        if (vmap[i].rtx == ssrc && vmap[i].ssrc) {
            *is_rtx = 1;
            return &vmap[i];
        }
    }
    return NULL;
}

static int vmap_used(void)
{
    int n = 0;
    pthread_mutex_lock(&vq_mu);
    for (int i = 0; i < VMAP_MAX; i++)
        n += vmap[i].ssrc != 0;
    pthread_mutex_unlock(&vq_mu);
    return n;
}

// mu held (rx). 1 when the datagram is video and was queued (or dropped for a full queue).
static int video_take(const uint8_t *pkt, size_t n)
{
    if (n < 12 || n > VQ_PKT || (pkt[0] >> 6) != 2 || (pkt[1] >= 200 && pkt[1] <= 206))
        return 0; // not RTP, or RTCP
    const unsigned pt = pkt[1] & 0x7f;
    if (pt == VAU_RTP_PT)
        return 0; // audio stays on its own path, untouched
    const uint32_t ssrc = (uint32_t)pkt[8] << 24 | (uint32_t)pkt[9] << 16 | (uint32_t)pkt[10] << 8 | pkt[11];
    pthread_mutex_lock(&vq_mu);
    int is_rtx = 0;
    const vmap_entry *from = vmap_find(ssrc, &is_rtx);
    int video = pt == VRTP_PT_H264 || pt == VRTP_PT_H264_RTX || from;
    if (video && video_off_now()) {
        st_vq_off++;
        pthread_mutex_unlock(&vq_mu);
        return 1; // video_mode Off or the app not on screen: off the audio path, dropped, no work
    }
    if (video && !vlive_allows(&video_live, from ? from->user : "")) {
        st_vq_idle++; // until op 15 stops it: no decrypt, no reassembly, and it takes no live camera's slot
        pthread_mutex_unlock(&vq_mu);
        return 1;
    }
    if (video && vq) {
        if (vq_count == VQ_SLOTS) {
            st_vq_full++; // the video thread is behind: the newest goes, a PLI follows the gap
        } else {
            vq_pkt *q = &vq[(vq_head + vq_count) % VQ_SLOTS];
            q->len = (uint16_t)n;
            q->stream = 0;
            memcpy(q->b, pkt, n);
            vq_count++;
            st_vq_in++;
            pthread_cond_signal(&vq_cv);
        }
    }
    pthread_mutex_unlock(&vq_mu);
    return video;
}

typedef struct {
    vrtp_rx rx;
    int used;
    int stream; // the watched Go Live's, not a camera in the call
    int64_t used_ms;
    unsigned bytes;
    vau_video_rx dv;  // DAVE decrypt and the first-keyframe gate
    int sps_logged;
    // Phase 2a decode (video_decode.h): only while prefs video_decode is on
    vdec *dec;                 // NULL: none (off, not yet, or refused)
    int slot;                  // vslots index, valid while dec
    vdec_stats dstat;          // the decoder's counters, kept after it closes
    unsigned dropped_overload; // delivered units not decoded: no decoder slot, backlog, ring full
    unsigned wait_key;         // units before the decoder existed (no keyframe yet)
    int skip_to_key;           // backlog: skip until the next keyframe
    int dec_refused;           // the last try for a decoder failed (logged once)
    int first_logged;
    int ext_logged;     // its RTP header extensions (and so the orientation's id) were logged
    int orient;         // the orientation applied to its pictures (video_orient.h), -1 not logged yet
    int hw_seq_known;   // video_hwdec: the RTP sequence number after the last forwarded unit is known
    uint16_t hw_next_seq;
    int64_t pli_since;  // when it started wanting a keyframe (video_keyreq.h orders by it), 0 not
    vrec_load load;     // its recent decode time (video_recover.h): who skips on a backlog
    vrec_stream watch;  // units without a picture: resync, then reopen (no rejoin needed)
    int watch_on;       // watch initialised (the struct starts zeroed)
} video_stream;
static vrec_load video_load_total; // the video thread only: every stream's decode time

// ---- DAVE decrypt of a reassembled unit (voice_video.h) --------------------------------

static const char *dave_rc_text(int rc)
{
    switch (rc) {
    case DAVE_DECRYPTOR_RESULT_CODE_DECRYPTION_FAILURE:
        return "dave: decryption failed";
    case DAVE_DECRYPTOR_RESULT_CODE_MISSING_KEY_RATCHET:
        return "dave: missing key ratchet";
    case DAVE_DECRYPTOR_RESULT_CODE_INVALID_NONCE:
        return "dave: invalid nonce";
    case DAVE_DECRYPTOR_RESULT_CODE_MISSING_CRYPTOR:
        return "dave: missing cryptor";
    default:
        return "dave: failed";
    }
}

static void video_rx_failed(vau_video_rx *st, int rc, const char *why)
{
    st->failed++;
    st->invalid_nonce += rc == DAVE_DECRYPTOR_RESULT_CODE_INVALID_NONCE;
    st->have_key = 0; // what follows references a unit we do not have
    st->last_rc = rc;
    st->last_error = why;
}

void vau_video_rx_fail(vau_video_rx *st, const char *why)
{
    st->frames++;
    video_rx_failed(st, 0, why);
}

int vau_video_open_unit(vau_video_rx *st, DAVEDecryptorHandle dec, const uint8_t *au, size_t n, int keyframe,
                        uint8_t **buf, size_t *cap, const uint8_t **out, size_t *out_len)
{
    st->frames++;
    *out = NULL;
    *out_len = 0;
    if (!au || !n) {
        video_rx_failed(st, 0, "empty unit");
        return VAU_VIDEO_DROP;
    }
    const uint8_t *plain = au;
    size_t m = n;
    if (dec) {
        // libdave's plaintext is never longer than the protocol frame (its max-plaintext size
        // is the encrypted size), so n bytes are enough.
        if (*cap < n) {
            size_t want = (n + 0xffff) & ~(size_t)0xffff;
            uint8_t *b = realloc(*buf, want);
            if (!b) {
                video_rx_failed(st, 0, "no memory");
                return VAU_VIDEO_DROP;
            }
            *buf = b;
            *cap = want;
        }
        size_t got = 0;
        const int rc = (int)daveDecryptorDecrypt(dec, DAVE_MEDIA_TYPE_VIDEO, au, n, *buf, *cap, &got);
        if (rc != DAVE_DECRYPTOR_RESULT_CODE_SUCCESS || !got || got > *cap) {
            video_rx_failed(st, rc ? rc : DAVE_DECRYPTOR_RESULT_CODE_DECRYPTION_FAILURE, dave_rc_text(rc));
            return VAU_VIDEO_DROP;
        }
        plain = *buf;
        m = got;
    }
    st->decrypted++;
    if (keyframe) {
        st->keyframes++;
        st->have_key = 1;
    }
    if (!st->have_key) { // a P unit before any keyframe we could open: undecodable
        st->before_key++;
        return VAU_VIDEO_DROP;
    }
    st->delivered++;
    *out = plain;
    *out_len = m;
    return VAU_VIDEO_DELIVER;
}

int vau_h264_sps_info(const uint8_t *au, size_t n, unsigned *profile, unsigned *constraints, unsigned *level)
{
    for (size_t i = 0; i + 3 < n; i++) {
        if (au[i] || au[i + 1] || au[i + 2] != 1)
            continue;
        const size_t h = i + 3; // the NAL header, after a 3-byte (or the tail of a 4-byte) start code
        if ((au[h] & 0x1f) == 7 && h + 3 < n) {
            *profile = au[h + 1];
            *constraints = au[h + 2];
            *level = au[h + 3];
            return 0;
        }
        i = h - 1;
    }
    return -1;
}

static const char *h264_profile_name(unsigned profile, unsigned constraints)
{
    switch (profile) {
    case 66:
        return constraints & 0x40 ? "Constrained Baseline" : "Baseline";
    case 77:
        return "Main";
    case 88:
        return "Extended";
    case 100:
        return constraints & 0x0c ? "Constrained High" : "High";
    case 110:
        return "High 10";
    case 122:
        return "High 4:2:2";
    case 244:
        return "High 4:4:4";
    default:
        return "other";
    }
}

// ---- the sink: Phase 1 dumps, Phase 2a will decode here --------------------------------
// Video thread only.
static vdump video_dump;
static uint8_t *video_plain;
static size_t video_plain_cap;

static unsigned video_dump_wanted(void)
{
    const char *env = getenv("DCORD_VIDEO_DUMP"); // host runs; the console uses prefs video_dump
    const int setting = env && *env ? atoi(env) : prefs_get("video_dump");
    return setting == VDUMP_DECODED_SETTING ? 0 : vdump_frames_wanted(setting); // 3: decoded frames instead
}

static const char *video_dump_dir(void)
{
    const char *env = getenv("DCORD_VIDEO_DUMP_DIR");
    if (env && *env)
        return env;
#ifdef __PROSPERO__
    return "/data/dcord/video-dump"; // /user/data/dcord/video-dump; the core's data dir (main.c)
#else
    return "video-dump"; // the host core's data dir is its working directory
#endif
}

static void video_dump_finished(const char *why_now)
{
    vdump *d = &video_dump;
    unsigned werr, qfull;
    vdump_totals(&werr, &qfull);
    LOG("video dump: done (%s): %u frames, %zu bytes in %s (index %s), write errors %u; on a PC: "
        "ffprobe -f h264 -show_streams -count_frames <file>",
        d->why ? d->why : why_now, d->frames, d->bytes, d->h264, d->idx, werr);
}

// ---- Phase 2a: decode (video_decode.h), behind prefs video_decode ---------------------------
// One decoder per user, at most VDEC_MAX_DECODERS; each owns a latest-wins NV12 ring that
// vau_video_latest_frame reads. used/ssrc/user change on the video thread only, under vq_mu
// (readers look them up there); the ring has its own lock and is never freed.
typedef struct {
    int used;
    uint32_t ssrc;
    char user[VAU_ID];
    vdec_ring ring;
    // The quality ladder (video_policy.h): written by the video thread under vq_mu, read by
    // vau_video_get_quality (GET /api/voice, GET /api/video_frame, op 15) under vq_mu.
    int ladder_on;
    int role; // VROLE_THUMB / _FULL / _WATCH when the ladder last looked
    vq_ladder ladder;
} vdec_slot;
static vdec_slot vslots[VDEC_SLOTS];

// ---- video_mode, the app's views, the ladder (voice_video.h) ---------------------------------
static _Atomic unsigned video_quality_gen;         // op 15 must follow
#define VVIEW_MAX (VLIVE_BUDGET + 12) // more than are ever asked for at once: rotation brings new users in
#define VVIEW_FULL_MS 1500 // a Watch-stream request this recent makes the user's role FULL
static struct {
    char user[VAU_ID];
    int64_t seen_ms;               // last request of any role: the entry to reuse is the longest unseen
    int64_t full_ms;               // last FULL or WATCH request, 0 none
    int64_t watch_ms;              // last WATCH request (the viewer), 0 none
    unsigned consumed, stale;      // the app's cumulative counters for that user
} vviews[VVIEW_MAX];               // vq_mu

void vau_video_set_mode(int mode)
{
    mode = vmode_clamp(mode);
    const int was = atomic_exchange(&video_mode_now, mode);
    if (was != mode) {
        LOG("video: mode %s -> %s%s", vmode_name(was), vmode_name(mode),
            mode == VMODE_OFF ? " (rx drops video, decoders close, no frames to the app)" : "");
        atomic_fetch_add(&video_quality_gen, 1);
    }
}
int vau_video_mode(void) { return video_off_now() ? VMODE_OFF : atomic_load(&video_mode_now); }

void vau_video_focus_beat(int focused)
{
    pthread_mutex_lock(&vq_mu);
    const int ev = vfocus_core_beat(&video_focus, focused, now_ms());
    atomic_store(&video_focus_ok, vfocus_core_allowed(&video_focus));
    pthread_mutex_unlock(&vq_mu);
    if (ev != VFOCUS_EV_NONE) {
        atomic_store(&video_focus_event, ev); // the video thread closes or reopens, and logs it
        atomic_fetch_add(&video_quality_gen, 1); // op 15 follows (video SSRCs at 0 / back to T0)
    }
}

void vau_video_set_live(const char *list)
{
    pthread_mutex_lock(&vq_mu);
    const int changed = vlive_parse(&video_live, list);
    if (changed)
        video_live_gen++;
    pthread_mutex_unlock(&vq_mu);
    if (changed)
        atomic_fetch_add(&video_quality_gen, 1); // op 15: the new ones on, the others off
}

static _Atomic int video_cameras; // cameras on in the call (vau_video_set_cameras)
void vau_video_set_cameras(int n)
{
    const int was = atomic_exchange(&video_cameras, n);
    if ((was >= VCROWD_CAMERAS) != (n >= VCROWD_CAMERAS)) {
        LOG("video: %d cameras on: %s", n,
            n >= VCROWD_CAMERAS ? "crowded, tiles held at T0 (lowest layer)" : "tiles ladder as before");
        atomic_fetch_add(&video_quality_gen, 1);
    }
}

int vau_video_live(const char *user_id)
{
    pthread_mutex_lock(&vq_mu);
    const int r = !video_live.known ? -1 : vlive_has(&video_live, user_id);
    pthread_mutex_unlock(&vq_mu);
    return r;
}

static void video_decoder_release(video_stream *s, const char *why);
// Video thread, before a batch when the list changed: cameras off the list give their decoder and
// reassembly memory back first, so those on it always find a slot (the list is no longer than the slots).
static void video_live_apply(video_stream *vs)
{
    pthread_mutex_lock(&vq_mu);
    const vlive_set live = video_live;
    char who[VRX_CALL][VAU_ID];
    for (int i = 0; i < VRX_CALL; i++) {
        int r = 0;
        const vmap_entry *e = vs[i].used ? vmap_find(vs[i].rx.ssrc, &r) : NULL;
        snprintf(who[i], sizeof who[i], "%s", e ? e->user : "");
    }
    pthread_mutex_unlock(&vq_mu);
    for (int i = 0; i < VRX_CALL; i++) {
        if (!vs[i].used)
            continue;
        if (vlive_allows(&live, who[i])) {
            vs[i].dec_refused = 0;
            if (!vs[i].dec)
                vs[i].rx.want_pli = 1;
            continue;
        }
        video_decoder_release(&vs[i], "not its turn");
        vrtp_free(&vs[i].rx);
        memset(&vs[i], 0, sizeof vs[i]);
    }
}

// Video thread, every pass: the heartbeat timeout, then the teardown or the restart. Off closes
// every decoder now (not only skips drawing); back on asks each stream for a keyframe so the
// decoders reopen at their start tier (T0 tiles, T1 watched) and the ladder climbs again.
static void video_focus_tick(video_stream *vs, int nvs, int64_t now)
{
    pthread_mutex_lock(&vq_mu);
    const int lost = vfocus_core_tick(&video_focus, now);
    if (lost)
        atomic_store(&video_focus_ok, 0);
    pthread_mutex_unlock(&vq_mu);
    if (lost) {
        atomic_store(&video_focus_event, lost);
        atomic_fetch_add(&video_quality_gen, 1);
    }
    const int ev = atomic_exchange(&video_focus_event, VFOCUS_EV_NONE);
    if (atomic_load(&video_focus_bypass))
        return;
    if (video_off_now()) {
        int closed = 0;
        for (int i = 0; i < nvs; i++)
            if (vs[i].used && vs[i].dec) {
                video_decoder_release(&vs[i], "app not focused");
                closed++;
            }
        if (ev == VFOCUS_EV_BACKGROUNDED)
            LOG("video focus: app backgrounded, decoders closed (%d)", closed);
        else if (ev == VFOCUS_EV_LOST)
            LOG("video focus: heartbeat lost 5s, decoders closed (%d)", closed);
        else if (closed)
            LOG("video focus: video off, decoders closed (%d)", closed);
    } else if (ev == VFOCUS_EV_RESUMED) {
        for (int i = 0; i < nvs; i++)
            if (vs[i].used)
                vs[i].rx.want_pli = 1, vs[i].dec_refused = 0;
        LOG("video focus: app resumed, restarting at T0");
    }
}
unsigned vau_video_quality_gen(void) { return atomic_load(&video_quality_gen); }

void vau_video_note_view(const char *user_id, int role, unsigned consumed, unsigned stale)
{
    if (!user_id || !*user_id)
        return;
    pthread_mutex_lock(&vq_mu);
    int slot = -1, oldest = 0;
    for (int i = 0; i < VVIEW_MAX; i++) {
        if (!strcmp(vviews[i].user, user_id))
            slot = i;
        if (vviews[i].seen_ms < vviews[oldest].seen_ms)
            oldest = i;
    }
    if (slot < 0) {
        slot = oldest;
        memset(&vviews[slot], 0, sizeof vviews[slot]);
        snprintf(vviews[slot].user, sizeof vviews[slot].user, "%s", user_id);
    }
    vviews[slot].seen_ms = now_ms();
    if (role != VROLE_THUMB)
        vviews[slot].full_ms = now_ms();
    if (role == VROLE_WATCH)
        vviews[slot].watch_ms = now_ms();
    vviews[slot].consumed = consumed;
    vviews[slot].stale = stale;
    pthread_mutex_unlock(&vq_mu);
    void (*hook)(const char *) = atomic_load(&stream_view_hook);
    if (hook && role != VROLE_THUMB && sw_screen_user(user_id))
        hook(sw_screen_user(user_id)); // the viewer is up: this is the subscription (stream_watch.h)
}

// vq_mu held.
static int vview_find(const char *user)
{
    for (int i = 0; i < VVIEW_MAX; i++)
        if (vviews[i].user[0] && !strcmp(vviews[i].user, user))
            return i;
    return -1;
}

int vau_video_get_quality(const char *user_id, vau_video_quality *q)
{
    int found = 0;
    pthread_mutex_lock(&vq_mu);
    for (int i = 0; user_id && i < VDEC_SLOTS && !found; i++) {
        const vdec_slot *v = &vslots[i];
        if (!v->used || !v->ladder_on || strcmp(v->user, user_id))
            continue;
        found = 1;
        q->tier = v->ladder.tier;
        q->changes = v->ladder.changes;
        q->role = v->role;
        q->single_layer = v->ladder.single_layer;
        vq_transport(v->ladder.tier, &q->max_w, &q->max_h, &q->interval_ms);
    }
    pthread_mutex_unlock(&vq_mu);
    return found;
}

// Once a second on the video thread: one sample per decoded stream into its ladder; tier
// changes are logged with their reason and metrics, and op 15 is asked to follow.
static void video_ladder_tick(video_stream *vs, int nvs, int64_t now)
{
    const int mode = vau_video_mode();
    const int cameras = atomic_load(&video_cameras);
    for (int i = 0; i < nvs; i++) {
        video_stream *s = &vs[i];
        if (!s->used || !s->dec)
            continue;
        vdec_slot *v = &vslots[s->slot];
        pthread_mutex_lock(&vq_mu);
        const int w = vview_find(v->user);
        const int role = w < 0 ? VROLE_THUMB
                         : vviews[w].watch_ms && now - vviews[w].watch_ms <= VVIEW_FULL_MS ? VROLE_WATCH
                         : vviews[w].full_ms && now - vviews[w].full_ms <= VVIEW_FULL_MS   ? VROLE_FULL
                                                                                           : VROLE_THUMB;
        const unsigned consumed = w >= 0 ? vviews[w].consumed : 0, stale = w >= 0 ? vviews[w].stale : 0;
        int layers = 0;
        for (int k = 0; k < VMAP_MAX; k++)
            layers += vmap[k].ssrc && !strcmp(vmap[k].user, v->user);
        vq_ladder l = v->ladder;
        const int on = v->ladder_on, was_role = v->role;
        pthread_mutex_unlock(&vq_mu);
        const int cap = vmode_role_cap_crowd(mode, role, cameras); // a crowded call: T0 but the watched
        if (cap < 0)
            continue; // Off: video_decode_unit closes the decoder on its next unit
        const int from = l.tier;
        int moved = 0;
        if (!on) {
            vq_ladder_start(&l, vmode_start_tier_crowd(mode, role, cameras), cap);
            LOG("video quality: ssrc %u user %s starts at T%d (%s, cap T%d, %d layer%s)", s->rx.ssrc, v->user, l.tier,
                role == VROLE_WATCH ? "watched" : role == VROLE_FULL ? "large tile" : "thumbnail", cap, layers, layers == 1 ? "" : "s");
            moved = 1;
        } else if (role != was_role) { // a tile became the watched stream, or back
            vq_ladder_set_cap(&l, cap);
            const int start = vmode_start_tier_crowd(mode, role, cameras);
            if (role != VROLE_THUMB && l.tier < start)
                l.tier = start, l.changes++;
            l.good_since = -1;
            LOG("video quality: ssrc %u user %s T%d->T%d because role %s (cap T%d)", s->rx.ssrc, v->user, from, l.tier,
                role == VROLE_WATCH ? "watched" : role == VROLE_FULL ? "large tile" : "thumbnail", cap);
            moved = 1;
        } else if (vq_ladder_set_cap(&l, cap) < 0) {
            LOG("video quality: ssrc %u T%d->T%d because video_mode %s caps it", s->rx.ssrc, from, l.tier,
                vmode_name(mode));
            moved = 1;
        }
        l.single_layer = layers <= 1;
        vq_sample smp = {s->dv.decrypted,  s->dstat.errors, s->dropped_overload + v->ring.dropped,
                         s->dstat.total_us, s->dstat.timed,  consumed,
                         stale};
        const int before = l.tier;
        if (vq_ladder_step(&l, &smp, now) != 0) {
            char line[240];
            vq_ladder_describe(&l, s->rx.ssrc, before, line, sizeof line);
            LOG("%s", line);
            moved = 1;
        }
        pthread_mutex_lock(&vq_mu);
        if (v->used && v->ssrc == s->rx.ssrc) {
            v->ladder = l;
            v->ladder_on = 1;
            v->role = role;
        }
        pthread_mutex_unlock(&vq_mu);
        if (moved)
            atomic_fetch_add(&video_quality_gen, 1);
    }
}
static vdump_dec video_ddump; // the decoded-frame dump (video thread only)
#define VDEC_BACKLOG (VQ_SLOTS / 2) // queued datagrams that mean decode is behind: skip to a keyframe

// 0 off; 1..VDEC_MAX_THREADS decode threads. DCORD_VIDEO_DECODE_TEST=N (host runs) turns it on.
static int video_decode_threads(void)
{
    const int pref = prefs_get("video_decode");
    const char *env = getenv("DCORD_VIDEO_DECODE_TEST");
    if (env && *env && atoi(env) > 0)
        return pref > 0 ? pref : 1;
    return pref;
}

// Decoded pictures to dump: prefs video_dump 3 (VDUMP_DEFAULT_FRAMES), or DCORD_VIDEO_DECODE_TEST=N.
static unsigned video_decoded_dump_wanted(void)
{
    const char *env = getenv("DCORD_VIDEO_DECODE_TEST");
    if (env && *env && atoi(env) > 0)
        return vdump_frames_wanted(atoi(env));
    const char *denv = getenv("DCORD_VIDEO_DUMP");
    const int setting = denv && *denv ? atoi(denv) : prefs_get("video_dump");
    return setting == VDUMP_DECODED_SETTING ? VDUMP_DEFAULT_FRAMES : 0;
}

static void video_decoder_release(video_stream *s, const char *why)
{
    if (!s->dec)
        return;
    vdec_get_stats(s->dec, &s->dstat);
    vdec_close(s->dec);
    s->dec = NULL;
    vdec_slot *v = &vslots[s->slot];
    pthread_mutex_lock(&vq_mu);
    v->used = 0;
    v->ssrc = 0;
    v->user[0] = 0;
    v->ladder_on = 0; // the next decoder starts low again
    pthread_mutex_unlock(&vq_mu);
    atomic_fetch_add(&video_quality_gen, 1);
    vdec_ring_reset(&v->ring, 0);
    LOG("video decode: ssrc %u decoder closed (%s): decoded %u (key %u) errors %u", s->rx.ssrc, why,
        s->dstat.decoded, s->dstat.keyframes_decoded, s->dstat.errors);
}

// A decoder for this stream. NULL, or a static reason it was refused.
static const char *video_decoder_acquire(video_stream *s, const char *who, int threads)
{
    int used[VDEC_SLOTS];
    const char *users[VDEC_SLOTS];
    pthread_mutex_lock(&vq_mu);
    for (int i = 0; i < VDEC_SLOTS; i++)
        used[i] = vslots[i].used, users[i] = vslots[i].user;
    // Cameras share the first VDEC_CAMERAS rings; the last is kept for the Go Live being watched.
    const int slot = s->stream ? (used[VDEC_SLOTS - 1] ? -1 : VDEC_SLOTS - 1)
                               : vslot_choose(used, users, VDEC_CAMERAS, who); // video_policy.h (tested)
    pthread_mutex_unlock(&vq_mu);
    if (slot == -2)
        return "this user has a decoder already (another layer)";
    if (slot < 0)
        return "every decoder is in use";
    vdec *d = vdec_open(threads);
    if (!d)
        return vdec_available() ? "decoder open failed" : "no H.264 decoder in this build";
    vdec_ring_reset(&vslots[slot].ring, s->rx.ssrc);
    pthread_mutex_lock(&vq_mu);
    vslots[slot].used = 1;
    vslots[slot].ssrc = s->rx.ssrc;
    snprintf(vslots[slot].user, sizeof vslots[slot].user, "%s", who);
    pthread_mutex_unlock(&vq_mu);
    s->dec = d;
    s->slot = slot;
    memset(&s->dstat, 0, sizeof s->dstat);
    LOG("video decode: ssrc %u user %s decoder open (%d thread%s, %d of %d in use)", s->rx.ssrc, who[0] ? who : "?",
        threads, threads == 1 ? "" : "s", vdec_open_count(), VDEC_MAX_DECODERS);
    return NULL;
}

static void video_ddump_finished(void)
{
    const vdump_dec *d = &video_ddump;
    unsigned werr, qfull;
    vdump_totals(&werr, &qfull);
    LOG("video decode dump: done (%s): %u frames %ux%u, %zu bytes in %s (luma of the first %u as %s-<n>.pgm), "
        "write errors %u", d->why ? d->why : "", d->frames, d->width, d->height, d->bytes, d->y4m,
        VDUMP_PGM_FRAMES, d->pgm_stem, werr);
}

// ---- forwarding to the app's hardware decoder (prefs video_hwdec, src/video_au.h) ---------------
// The units are taken here, after DAVE opened them and before the software decoder: the same
// plain Annex-B the core decodes. With video_hwdec 0 nothing below runs (one pref read per unit).
static vfwd_queue hwq;
static pthread_once_t hwq_once = PTHREAD_ONCE_INIT;
static void hwq_init(void)
{
    vfwd_q_init(&hwq, (uint32_t)(vfwd_mono_us() >> 10)); // a restarted core is a new generation
}

// Video thread. Copies the unit when the app subscribes to who; asks for a keyframe when it asked.
static void video_hw_forward(video_stream *s, const char *who, const vrtp_frame *f, const uint8_t *au, size_t n)
{
    pthread_once(&hwq_once, hwq_init);
    const int64_t now = now_ms();
    if (!who[0] || !vfwd_q_wanted(&hwq, who, now))
        return;
    // A unit lost before this one (reassembly gave up on it, or DAVE refused it): the app's decoder
    // must not take a P unit whose reference it never got. The RTP numbers of consecutive units touch.
    if (s->hw_seq_known && f->first_seq != s->hw_next_seq)
        vfwd_q_mark_gap(&hwq);
    s->hw_seq_known = 1;
    s->hw_next_seq = (uint16_t)(f->last_seq + 1);
    vdec_sps sps;
    unsigned w = 0, h = 0;
    if (f->keyframe && vdec_sps_parse(au, n, &sps) == 0)
        w = sps.width, h = sps.height;
    const int r = vfwd_q_push(&hwq, who, s->rx.ssrc, au, n, f->ts, f->keyframe, w, h, now, vfwd_mono_us());
    if (vfwd_q_take_want_key(&hwq))
        s->rx.want_pli = 1; // the app's decoder waits for a keyframe (vrtp rate-limits the PLI)
    static unsigned logged;
    if (r == 1 && f->keyframe && logged < 8) {
        logged++;
        LOG("video hwdec: forwarding ssrc %u user %s to the app, keyframe %zu B %ux%u (queued %u, evicted %u)",
            s->rx.ssrc, who, n, w, h, hwq.count, hwq.evicted);
    }
}

// mode 2: the app decodes who in hardware, the core does not decode it too.
static int video_hw_exclusive(const char *who)
{
    if (prefs_get("video_hwdec") < 2 || !who[0])
        return 0;
    pthread_once(&hwq_once, hwq_init);
    return vfwd_q_wanted(&hwq, who, now_ms());
}

// The synthetic source (prefs video_hwdec_synth): a file looped at 30 fps as VFWD_SYNTH_USER, through
// the same queue, so the app's side can be measured on the console without a call.
static const char *hw_synth_path(void)
{
    const char *env = getenv("DCORD_HWDEC_SYNTH");
    if (env && *env)
        return env;
#ifdef __PROSPERO__
    return "/data/dcord/hwdec-synth.h264";
#else
    return "hwdec-synth.h264";
#endif
}

static void *hw_synth_thread(void *arg)
{
    (void)arg;
    const char *path = hw_synth_path();
    FILE *fp = fopen(path, "rb");
    uint8_t *data = NULL;
    size_t n = 0;
    if (fp) {
        fseek(fp, 0, SEEK_END);
        const long size = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (size > 0 && size <= (64L << 20) && (data = malloc((size_t)size)))
            n = fread(data, 1, (size_t)size, fp);
        fclose(fp);
    }
    size_t offs[4096], lens[4096];
    unsigned units = 0, keys = 0;
    for (size_t off = 0; data && off < n && units < 4096;) {
        const size_t len = vfwd_split_next(data + off, n - off);
        if (!len)
            break;
        offs[units] = off, lens[units] = len;
        keys += (vdec_nal_types(data + off, len) >> 5) & 1u;
        units++;
        off += len;
    }
    if (!units || !keys) {
        LOG("video hwdec synth: %s: %s (%zu bytes, %u units, %u keyframes): no synthetic stream", path,
            data ? "no usable units" : "cannot read", n, units, keys);
        free(data);
        return NULL;
    }
    LOG("video hwdec synth: %s %zu bytes, %u units, %u keyframes, 30 fps as user %s", path, n, units, keys,
        VFWD_SYNTH_USER);
    uint32_t source = 0x5e000001u, loops = 0;
    for (;;) {
        if (prefs_get("video_hwdec") <= 0 || prefs_get("video_hwdec_synth") <= 0 ||
            !vfwd_q_wanted(&hwq, VFWD_SYNTH_USER, now_ms())) {
            usleep(100000);
            continue;
        }
        uint64_t next = vfwd_mono_us();
        for (unsigned i = 0; i < units; i++) {
            const uint64_t t = vfwd_mono_us();
            if (next > t)
                usleep((useconds_t)(next - t));
            next += 33333;
            const uint8_t *au = data + offs[i];
            const int key = (vdec_nal_types(au, lens[i]) >> 5) & 1u;
            vdec_sps sps;
            unsigned w = 0, h = 0;
            if (key && vdec_sps_parse(au, lens[i], &sps) == 0)
                w = sps.width, h = sps.height;
            if (vfwd_q_push(&hwq, VFWD_SYNTH_USER, source, au, lens[i], i * 3000u, key, w, h, now_ms(),
                            vfwd_mono_us()) == 0)
                break; // the subscriber went
        }
        source++; // the next loop is a new stream: RESTART, a new generation
        if (++loops <= 3 || loops % 30 == 0)
            LOG("video hwdec synth: loop %u done (pushed %u, evicted %u, reads %u, empty reads %u, read %llu B)",
                loops, hwq.pushed, hwq.evicted, hwq.reads, hwq.empty_reads, (unsigned long long)hwq.bytes_read);
    }
    return NULL;
}
static pthread_once_t hw_synth_once = PTHREAD_ONCE_INIT;
static void hw_synth_start(void)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_t th;
    const int rc = pthread_create(&th, &attr, hw_synth_thread, NULL);
    pthread_attr_destroy(&attr);
    LOG("video hwdec synth: thread start rc %d", rc);
}

size_t vau_video_au_read(const char *user_id, uint64_t after, int wait_ms, int need_key, uint8_t *dst, size_t cap,
                         unsigned *records)
{
    *records = 0;
    if (!user_id || !user_id[0] || prefs_get("video_hwdec") <= 0)
        return 0;
    pthread_once(&hwq_once, hwq_init);
    if (strcmp(user_id, VFWD_SYNTH_USER) == 0 && prefs_get("video_hwdec_synth") > 0)
        pthread_once(&hw_synth_once, hw_synth_start);
    return vfwd_q_read(&hwq, user_id, after, wait_ms, need_key, dst, cap, records);
}

// One decrypted unit into the stream's decoder; the picture into its ring. Video thread only;
// costs the decode call and one NV12 copy, never a wait.
static void video_decode_unit(video_stream *s, const char *who, const vrtp_frame *f, const uint8_t *au, size_t n)
{
    const int threads = video_decode_threads();
    if (threads > 0 && video_hw_exclusive(who)) { // video_hwdec 2: the app decodes this one in hardware
        if (s->dec)
            video_decoder_release(s, "decoded in hardware by the app (video_hwdec 2)");
        return;
    }
    if (threads <= 0) { // off: exactly the Phase 1 path
        if (s->dec)
            video_decoder_release(s, "video_decode off");
        return;
    }
    if (vau_video_mode() == VMODE_OFF) { // the app is not on screen (vfocus): nothing decoded
        if (s->dec)
            video_decoder_release(s, "app not focused");
        return;
    }
    if (!s->dec) {
        if (!f->keyframe) {
            if (s->dec_refused)
                s->dropped_overload++;
            else
                s->wait_key++;
            return;
        }
        const char *why = video_decoder_acquire(s, who, threads > VDEC_MAX_THREADS ? VDEC_MAX_THREADS : threads);
        if (why) {
            if (!s->dec_refused)
                LOG("video decode: ssrc %u user %s not decoded: %s", s->rx.ssrc, who[0] ? who : "?", why);
            s->dec_refused = 1;
            s->dropped_overload++;
            return;
        }
        s->dec_refused = 0;
        vrec_init(&s->watch);
        s->watch_on = 1;
    }
    if (!s->watch_on)
        vrec_init(&s->watch), s->watch_on = 1;
    const int64_t t_ms = now_ms();
    // Overload: the receive queue backs up while we decode. P units cannot be skipped one by
    // one, so skip to the next keyframe and ask for one (the PLI is paced, video_keyreq.h). Only
    // the streams taking their share of the decode time or more skip (video_recover.h): one slow
    // camera no longer freezes every tile and asks every sender for a keyframe at once.
    if (f->keyframe) {
        s->skip_to_key = 0;
    } else if (!s->skip_to_key) {
        pthread_mutex_lock(&vq_mu);
        const unsigned backlog = vq_count;
        pthread_mutex_unlock(&vq_mu);
        const double own = vrec_load_now(&s->load, t_ms), total = vrec_load_now(&video_load_total, t_ms);
        if (vrec_should_skip(backlog, VDEC_BACKLOG, own, total, vdec_open_count())) {
            s->skip_to_key = 1;
            vdec_resync(s->dec, "overload: receive queue backlog");
            s->rx.want_pli = 1;
            LOG("video decode: ssrc %u behind (%u datagrams queued, %.0f%% of the decode time): skipping to the next "
                "keyframe", s->rx.ssrc, backlog, total > 0.0 ? own * 100.0 / total : 100.0);
        }
    }
    if (s->skip_to_key) {
        s->dropped_overload++;
        return;
    }
    vdec_picture pic;
    const uint64_t d0 = vfwd_mono_us();
    const int r = vdec_decode(s->dec, au, n, (int64_t)f->ts, &pic);
    const double d_us = (double)(vfwd_mono_us() - d0);
    vrec_load_add(&s->load, t_ms, d_us);
    vrec_load_add(&video_load_total, t_ms, d_us);
    if (r == VDEC_ERROR || r == VDEC_DROPPED)
        s->rx.want_pli = 1; // the decoder waits for a keyframe
    // A decoder that takes units and gives no picture (video_recover.h): resync and ask for a keyframe;
    // the second time in VREC_WINDOW_MS close it (it reopens on the next keyframe). No rejoin.
    // Waiting for a keyframe (VDEC_DROPPED) is not a stall: the PLI covers it.
    const int act = r == VDEC_FRAME     ? (vrec_picture(&s->watch, t_ms), VREC_OK)
                    : r == VDEC_DROPPED ? VREC_OK
                                        : vrec_unit(&s->watch, t_ms);
    if (act == VREC_RESYNC) {
        LOG("video decode: ssrc %u no picture for %d ms: resync, keyframe asked", s->rx.ssrc, VREC_STALL_MS);
        vdec_resync(s->dec, "stalled: no picture");
        s->skip_to_key = 1;
        s->rx.want_pli = 1;
        return;
    }
    if (act == VREC_REOPEN) {
        video_decoder_release(s, "stalled again: reopened on the next keyframe");
        s->rx.want_pli = 1;
        return;
    }
    if (r == VDEC_FRAME) {
        vdec_ring *ring = &vslots[s->slot].ring;
        uint8_t *buf = vdec_ring_begin(ring, pic.size);
        if (!buf) {
            // both other slots are being read: counted in the ring's dropped (part of the overload drops)
        } else if (vdec_output(s->dec, buf, pic.size) != 0) {
            vdec_ring_abandon(ring);
        } else {
            vdump_dec *dd = &video_ddump;
            if (!dd->active && !dd->done) {
                const unsigned want = video_decoded_dump_wanted();
                if (want) {
                    char stem[80];
                    snprintf(stem, sizeof stem, "video-%lld-ssrc%u-decoded", (long long)time(NULL), f->ssrc);
                    const char *dir = video_dump_dir();
                    if (vdump_dec_begin(dd, dir, stem, f->ssrc, pic.width, pic.height, want,
                                        VDUMP_DECODED_MAX_BYTES) == 0) {
                        LOG("video decode dump: writing the first %u decoded frames (%ux%u) of ssrc %u to %s", want,
                            pic.width, pic.height, f->ssrc, dd->y4m);
                    } else {
                        LOG("video decode dump: cannot write in %s (errno %d)", dir, errno);
                        dd->done = 1;
                    }
                }
            }
            if (dd->active && dd->ssrc == f->ssrc) {
                vdump_dec_add(dd, buf, pic.width, pic.height);
                if (!dd->active)
                    video_ddump_finished();
            }
            // Which way up: the RTP extension if the sender uses it, else an SEI, else upright.
            const int sei = f->orient < 0 ? vorient_from_sei(au, n) : -1;
            const int orient = f->orient >= 0 ? f->orient : sei >= 0 ? sei : s->orient > 0 ? s->orient : 0;
            if (orient != s->orient) {
                LOG("video orient: ssrc %u user %s decoded %ux%u, turn %d clockwise%s (from %s)", s->rx.ssrc, who,
                    pic.width, pic.height, vorient_degrees((unsigned)orient),
                    (unsigned)orient & VORIENT_MIRROR ? " mirrored" : "",
                    f->orient >= 0 ? "RTP video-orientation" : sei >= 0 ? "SEI display orientation" : "no flag");
                s->orient = orient;
            }
            vdec_picture up = pic;
            up.keyframe = VFRAME_PIC(pic.keyframe, orient); // GET /api/video_frame turns it
            vdec_ring_publish(ring, &up, now_ms());
        }
    }
    vdec_get_stats(s->dec, &s->dstat);
    if (r == VDEC_FRAME && !s->first_logged) {
        s->first_logged = 1;
        LOG("video decode: ssrc %u first picture %ux%u%s in %.2f ms", s->rx.ssrc, pic.width, pic.height,
            pic.keyframe ? " (key)" : "", s->dstat.last_us / 1000.0);
    }
}

static void video_sink(video_stream *s, const char *who, const vrtp_frame *f, const uint8_t *au, size_t n)
{
    vdump *d = &video_dump;
    if (!d->active && !d->done && f->keyframe) { // a dump starts on a keyframe, SPS/PPS included
        const unsigned want = video_dump_wanted();
        if (want) {
            char stem[64];
            snprintf(stem, sizeof stem, "video-%lld-ssrc%u", (long long)time(NULL), f->ssrc);
            const char *dir = video_dump_dir();
            if (vdump_begin(d, dir, stem, f->ssrc, want, VDUMP_MAX_BYTES) == 0) {
                LOG("video dump: writing the first %u decrypted frames of ssrc %u (user %s) to %s", want, f->ssrc,
                    who, d->h264);
            } else {
                LOG("video dump: cannot write in %s (errno %d), no dump in this call", dir, errno);
                d->done = 1;
            }
        }
    }
    if (d->active && d->ssrc == f->ssrc) {
        vdump_add(d, au, n, f->keyframe, f->ts);
        if (!d->active)
            video_dump_finished("");
    }
    // video_hwdec: the same plain unit to the app's hardware decoder, when it subscribes to who.
    if (prefs_get("video_hwdec") > 0)
        video_hw_forward(s, who, f, au, n);
    // Phase 2a: the H.264 decoder takes the plain unit (docs/INAPP-VIDEO-PLAYER-DESIGN.md).
    video_decode_unit(s, who, f, au, n);
}

// mu held.
static peer *peer_by_user(const char *user_id)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (peers[i].used && strcmp(peers[i].user, user_id) == 0)
            return &peers[i];
    return NULL;
}

// The depacketizer's callback (video thread, no lock held): one complete Annex-B unit.
static void video_frame(void *user, const vrtp_frame *f)
{
    video_stream *s = user;
    s->bytes += (unsigned)f->len;
    char who[VAU_ID] = "";
    pthread_mutex_lock(&vq_mu);
    int is_rtx = 0;
    const vmap_entry *e = vmap_find(f->ssrc, &is_rtx);
    if (e)
        snprintf(who, sizeof who, "%s", e->user);
    pthread_mutex_unlock(&vq_mu);
    unsigned profile, constraints, level;
    if (f->keyframe && !s->sps_logged && vau_h264_sps_info(f->data, f->len, &profile, &constraints, &level) == 0) {
        s->sps_logged = 1; // SPS and PPS travel in the clear under DAVE: known even if decryption fails
        LOG("video rx: ssrc %u user %s SPS profile_idc %u (%s) constraints 0x%02x level_idc %u, keyframe %zu B",
            f->ssrc, who[0] ? who : "?", profile, h264_profile_name(profile, constraints), constraints, level,
            f->len);
    }
    const uint8_t *out = NULL;
    size_t out_len = 0;
    int verdict = VAU_VIDEO_DROP, tried = 0;
    // Order: vq_mu is released above; mu alone here (the documented order is mu, then vq_mu).
    // mu is held through the decrypt because peer_free may destroy the decryptor (<0.5 ms for a
    // 300 KB keyframe on the host, far under the engine's 20 ms tick).
    pthread_mutex_lock(&mu);
    if (s->stream) {
        if (vst.on && vst.dave_version >= 0) {
            tried = 1;
            if (vst.dave_version > 0 && !vst.vkeyed)
                vau_video_rx_fail(&s->dv, "no key");
            else
                verdict = vau_video_open_unit(&s->dv, vst.dave_version > 0 ? vst.vdave : NULL, f->data, f->len,
                                              f->keyframe, &video_plain, &video_plain_cap, &out, &out_len);
            if (verdict == VAU_VIDEO_DELIVER && !vst.plain_logged) {
                vst.plain_logged = 1;
                LOG("stream watch: first unit opened, the screen share is %s", vst.dave_version > 0
                        ? "DAVE end-to-end encrypted" : "NOT DAVE encrypted (transport encryption only)");
            }
        }
    } else if (video_on && attached) { // video_receive negotiated for this connection: else dormant
        tried = 1;
        if (dave_version <= 0) {
            verdict = vau_video_open_unit(&s->dv, NULL, f->data, f->len, f->keyframe, &video_plain,
                                          &video_plain_cap, &out, &out_len);
        } else if (!who[0]) {
            vau_video_rx_fail(&s->dv, "no user for this ssrc");
        } else {
            peer *p = peer_by_user(who);
            if (p && !p->vkeyed)
                peer_vkey(p);
            if (!p)
                vau_video_rx_fail(&s->dv, "no peer");
            else if (!p->vkeyed || !p->vdave)
                vau_video_rx_fail(&s->dv, "no key");
            else // the sender's VIDEO decryptor: sharing the audio one starved that sender's audio
                verdict = vau_video_open_unit(&s->dv, p->vdave, f->data, f->len, f->keyframe, &video_plain,
                                              &video_plain_cap, &out, &out_len);
        }
    }
    pthread_mutex_unlock(&mu);
    if (!tried)
        return;
    if (verdict == VAU_VIDEO_DELIVER)
        video_sink(s, who, f, out, out_len);
    else if (!s->dv.have_key)
        s->rx.want_pli = 1; // a fresh keyframe resynchronises (rate-limited by vrtp_take_keyframe_request)
}

static video_stream *video_stream_for(video_stream *vs, uint32_t ssrc, int stream, int64_t now)
{
    video_stream *free_one = NULL, *oldest = NULL;
    for (int i = stream ? VRX_CALL : 0; i < (stream ? VRX_MAX : VRX_CALL); i++) {
        if (vs[i].used && vs[i].rx.ssrc == ssrc) {
            vs[i].used_ms = now;
            return &vs[i];
        }
        if (!vs[i].used && !free_one)
            free_one = &vs[i];
        if (vs[i].used && (!oldest || vs[i].used_ms < oldest->used_ms))
            oldest = &vs[i];
    }
    video_stream *s = free_one ? free_one : oldest;
    if (s->used) {
        video_decoder_release(s, "stream replaced");
        vrtp_free(&s->rx);
    }
    memset(s, 0, sizeof *s);
    if (vrtp_init(&s->rx, ssrc, video_frame, s) != 0)
        return NULL;
    s->used = 1;
    s->stream = stream;
    s->used_ms = now;
    s->orient = -1;
    LOG("video rx: reassembling ssrc %u", ssrc);
    return s;
}

// A keyframe request to the Go Live's server, sealed with its key and its one nonce counter.
static int stream_send_pli(uint32_t ssrc)
{
    uint8_t pli[12], out[12 + 20];
    int r = -1;
    pthread_mutex_lock(&mu);
    if (vst.on && vst.fd >= 0) {
        const size_t n = vrtp_build_pli(pli, vst.self_ssrc, ssrc ^ STREAM_SSRC);
        const size_t m = voice_gcm_seal_rtcp(vst.key, vst.counter, pli, n, out, sizeof out);
        if (m) {
            vst.counter++;
            r = send(vst.fd, out, m, MSG_DONTWAIT) == (ssize_t)m ? 0 : -1;
        }
    }
    pthread_mutex_unlock(&mu);
    return r;
}

static void *video_main(void *arg)
{
    (void)arg;
    static vq_pkt batch[VQ_BATCH];
    static uint8_t plain[VQ_PKT];
    static video_stream vs[VRX_MAX];
    static uint32_t seen[32]; // (ssrc, pt) pairs already logged, Phase 0 evidence
    unsigned gen = 0, stream_gen = 0, live_gen = 0, n_seen = 0;
    unsigned st_open_fail = 0, st_bad = 0, st_other_pt = 0, st_unmapped_rtx = 0, st_pli = 0, st_pli_fail = 0;
    int64_t st_at = now_ms();
    static vkr_pacer video_pacer; // keyframe requests across the call (video_keyreq.h)
    vkr_init(&video_pacer);
    for (;;) {
        pthread_mutex_lock(&vq_mu);
        if (!vq_count) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 20 * 1000000L;
            if (ts.tv_nsec >= 1000000000L)
                ts.tv_sec++, ts.tv_nsec -= 1000000000L;
            pthread_cond_timedwait(&vq_cv, &vq_mu, &ts);
        }
        unsigned n = vq_count < VQ_BATCH ? vq_count : VQ_BATCH;
        for (unsigned i = 0; i < n; i++)
            batch[i] = vq[(vq_head + i) % VQ_SLOTS];
        vq_head = (vq_head + n) % VQ_SLOTS;
        vq_count -= n;
        uint8_t k[32], ks[32];
        memcpy(k, vq_key, sizeof k);
        memcpy(ks, vst_key_vq, sizeof ks);
        const unsigned cur_stream_gen = vst_gen;
        const uint32_t self_ssrc = vq_self_ssrc;
        const unsigned cur_gen = vq_gen;
        const unsigned cur_live_gen = video_live_gen;
        pthread_mutex_unlock(&vq_mu);
        if (cur_stream_gen != stream_gen) { // another Go Live (or none)
            stream_gen = cur_stream_gen;
            if (vs[VRX_CALL].used) {
                video_decoder_release(&vs[VRX_CALL], "the watched stream closed");
                vrtp_free(&vs[VRX_CALL].rx);
            }
            memset(&vs[VRX_CALL], 0, sizeof vs[VRX_CALL]);
        }
        if (cur_gen != gen) { // another connection (or none): nothing of the last one is valid
            for (int i = 0; i < VRX_CALL; i++)
                if (vs[i].used) {
                    video_decoder_release(&vs[i], "the call ended");
                    vrtp_free(&vs[i].rx);
                }
            memset(vs, 0, VRX_CALL * sizeof vs[0]); // the Go Live has a connection of its own
            n_seen = 0;
            gen = cur_gen;
            if (video_dump.active) {
                vdump_end(&video_dump, "the call ended");
                video_dump_finished("");
            }
            memset(&video_dump, 0, sizeof video_dump); // a new call may dump again
            if (video_ddump.active) {
                vdump_dec_end(&video_ddump, "the call ended");
                video_ddump_finished();
            }
            memset(&video_ddump, 0, sizeof video_ddump);
        }
        if (cur_live_gen != live_gen) { // another page, or the next turn
            live_gen = cur_live_gen;
            video_live_apply(vs);
        }
        const int64_t now = now_ms();
        for (unsigned i = 0; i < n; i++) {
            size_t m = voice_gcm_open(batch[i].stream ? ks : k, batch[i].b, batch[i].len, plain, sizeof plain);
            vrtp_hdr h;
            if (!m) {
                st_open_fail++;
                continue;
            }
            if (vrtp_parse(plain, m, &h) != 0) {
                st_bad++;
                continue;
            }
            if (batch[i].stream)
                h.ssrc ^= STREAM_SSRC;
            int is_rtx = h.pt == VRTP_PT_H264_RTX;
            uint32_t media = h.ssrc;
            pthread_mutex_lock(&vq_mu);
            int map_rtx = 0;
            vmap_entry *e = vmap_find(h.ssrc, &map_rtx);
            if (e && map_rtx)
                media = e->ssrc;
            const int its_turn = batch[i].stream || vlive_allows(&video_live, e ? e->user : "");
            char who[VAU_ID];
            snprintf(who, sizeof who, "%s", e ? e->user : "?");
            pthread_mutex_unlock(&vq_mu);
            if (!its_turn)
                continue; // queued before the list changed: it must not open a stream again
            is_rtx |= map_rtx;
            const uint32_t key_pair = h.ssrc ^ ((uint32_t)h.pt << 24);
            int logged = 0;
            for (unsigned j = 0; j < n_seen && !logged; j++)
                logged = seen[j] == key_pair;
            if (!logged && n_seen < 32) {
                seen[n_seen++] = key_pair;
                LOG("video rx: first packet ssrc %u pt %u (%s) user %s", h.ssrc, h.pt, is_rtx ? "rtx" : "media", who);
            }
            if (is_rtx) {
                if (media == h.ssrc || vrtp_rtx_unwrap(plain, &h) != 0) { // RTX we cannot map to its media
                    st_unmapped_rtx++;
                    continue;
                }
                h.ssrc = media;
            } else if (h.pt != VRTP_PT_H264) {
                st_other_pt++; // a codec we did not offer (AV1, VP8...): counted, not parsed
                continue;
            }
            video_stream *s = video_stream_for(vs, media, batch[i].stream, now);
            if (s && h.ext_len && s->ext_logged < 2 && (h.orient >= 0 || !s->ext_logged)) {
                // Once for the first extensions seen, once more for the first orientation.
                char ext[160];
                vorient_from_rtp_ext(plain + h.ext, h.ext_len, ext, sizeof ext);
                LOG("video rx: ssrc %u header extensions id(len)=first byte: %s%s", media, ext,
                    h.orient >= 0 ? " (video-orientation present)" : "");
                s->ext_logged = h.orient >= 0 ? 2 : 1;
            }
            if (s)
                vrtp_push(&s->rx, &h, plain + h.off, now);
        }
        // Keyframe requests, paced across the call (video_keyreq.h): a page of new tiles, a camera
        // joining or a backlog no longer sends every PLI in the same tick (each answered by a
        // 100-370 packet keyframe, all arriving together). First keyframes go first.
        vkr_cand kc[VRX_MAX];
        for (int i = 0; i < VRX_MAX; i++) {
            kc[i].want = 0;
            if (!vs[i].used)
                continue;
            vrtp_poll(&vs[i].rx, now);
            if (!vs[i].rx.want_pli) {
                vs[i].pli_since = 0;
                continue;
            }
            if (!vs[i].pli_since)
                vs[i].pli_since = now;
            kc[i].want = 1;
            kc[i].urgent = vs[i].stream || vs[i].rx.st.keyframes == 0; // the watched Go Live, or no picture yet
            kc[i].since_ms = vs[i].pli_since;
            kc[i].last_ms = vs[i].rx.last_pli_ms;
        }
        for (int i; (i = vkr_pick(&video_pacer, kc, VRX_MAX, now)) >= 0;) {
            kc[i].want = 0;
            vs[i].pli_since = 0;
            if (vrtp_take_keyframe_request(&vs[i].rx, now)) {
                uint8_t pli[12];
                size_t pn = vs[i].stream ? 0 : vrtp_build_pli(pli, self_ssrc, vs[i].rx.ssrc);
                if ((vs[i].stream ? stream_send_pli(vs[i].rx.ssrc) : vau_video_send_rtcp(pli, pn)) == 0)
                    st_pli++;
                else
                    st_pli_fail++;
            }
        }
        pthread_mutex_lock(&vq_mu);
        for (int i = 0; i < VRX_MAX; i++) {
            int r = 0;
            vmap_entry *e = vs[i].used ? vmap_find(vs[i].rx.ssrc, &r) : NULL;
            if (e && !r) {
                const vau_video_rx *dv = &vs[i].dv;
                e->frames = vs[i].rx.st.frames;
                e->keyframes = vs[i].rx.st.keyframes;
                e->packets = vs[i].rx.st.packets;
                e->decrypted = dv->decrypted;
                e->keyframes_decrypted = dv->keyframes;
                e->decrypt_failures = dv->failed;
                e->invalid_nonce = dv->invalid_nonce;
                e->dropped_before_key = dv->before_key;
                snprintf(e->last_error, sizeof e->last_error, "%s", dv->last_error ? dv->last_error : "");
                const vdec_stats *ds = &vs[i].dstat;
                e->decoded = ds->decoded;
                e->keyframes_decoded = ds->keyframes_decoded;
                e->decode_errors = ds->errors;
                e->decode_before_key = ds->dropped_before_key + vs[i].wait_key;
                e->dropped_overload = vs[i].dropped_overload + (vs[i].dec ? vslots[vs[i].slot].ring.dropped : 0);
                e->decode_us_last = ds->last_us;
                e->decode_us_max = ds->max_us;
                e->decode_us_total = ds->total_us;
                e->decode_timed = ds->timed;
                e->width = ds->width;
                e->height = ds->height;
                snprintf(e->decode_error, sizeof e->decode_error, "%s", ds->last_error);
            }
        }
        unsigned in = st_vq_in, full = st_vq_full, off = st_vq_off, idle = st_vq_idle;
        if (now - st_at >= 5000)
            st_vq_in = st_vq_full = st_vq_off = st_vq_idle = 0;
        const int live_n = video_live.known ? video_live.n : -1;
        pthread_mutex_unlock(&vq_mu);
        video_focus_tick(vs, VRX_MAX, now);
        static int64_t ladder_at;
        if (now - ladder_at >= 1000) { // the quality ladder samples once a second
            ladder_at = now;
            video_ladder_tick(vs, VRX_MAX, now);
        }
        if (now - st_at >= 5000) {
            if (off)
                LOG("video rx: 5 s %u video packets dropped unread, video is off", off);
            if (idle || (live_n >= 0 && in)) // 'live -1': no list from the app
                LOG("video live: %d on the app's list (budget %d), %d decoders open of %d, 5 s %u packets of other "
                    "cameras dropped unread", live_n, VLIVE_BUDGET, vdec_open_count(), VDEC_MAX_DECODERS, idle);
            if (in || full || st_open_fail || st_pli)
                LOG("video rx: 5 s queued %u (queue full %u, open failed %u, bad %u, other pt %u, rtx unmapped %u), "
                    "PLI sent %u (failed %u)", in, full, st_open_fail, st_bad, st_other_pt, st_unmapped_rtx, st_pli,
                    st_pli_fail);
            for (int i = 0; i < VRX_MAX; i++)
                if (vs[i].used) {
                    const vrtp_stats *t = &vs[i].rx.st;
                    const vau_video_rx *dv = &vs[i].dv;
                    LOG("video rx: ssrc %u pkts %u dup %u late %u lost %u malformed %u frames %u (key %u) "
                        "dropped %u resets %u, %u B", vs[i].rx.ssrc, t->packets, t->duplicates, t->late, t->lost,
                        t->malformed, t->frames, t->keyframes, t->dropped_frames, t->resets, vs[i].bytes);
                    LOG("video rx: ssrc %u dave ok %u (key %u) fail %u (invalid nonce %u) before key %u "
                        "delivered %u%s%s", vs[i].rx.ssrc, dv->decrypted, dv->keyframes, dv->failed,
                        dv->invalid_nonce, dv->before_key, dv->delivered, dv->last_error ? ", last error: " : "",
                        dv->last_error ? dv->last_error : "");
                    const vdec_stats *ds = &vs[i].dstat;
                    if (vs[i].dec || ds->units || vs[i].dropped_overload)
                        LOG("video decode: ssrc %u decoded %u (key %u) %ux%u errors %u before key %u overload drops %u, "
                            "ms last %.2f avg %.2f max %.2f%s%s", vs[i].rx.ssrc, ds->decoded, ds->keyframes_decoded,
                            ds->width, ds->height, ds->errors, ds->dropped_before_key + vs[i].wait_key,
                            vs[i].dropped_overload + (vs[i].dec ? vslots[vs[i].slot].ring.dropped : 0),
                            ds->last_us / 1000.0, ds->timed ? (double)ds->total_us / ds->timed / 1000.0 : 0.0,
                            ds->max_us / 1000.0, ds->last_error[0] ? ", last error: " : "", ds->last_error);
                }
            st_open_fail = st_bad = st_other_pt = st_unmapped_rtx = st_pli = st_pli_fail = 0;
            st_at = now;
        }
    }
    return NULL;
}

static void video_start(void)
{
    for (int i = 0; i < VDEC_SLOTS; i++)
        vdec_ring_init(&vslots[i].ring);
    vq = calloc(VQ_SLOTS, sizeof *vq);
    if (!vq) {
        LOG("video rx: no memory for the queue, video receive off");
        return;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_t th;
    video_thread_ok = pthread_create(&th, &attr, video_main, NULL) == 0;
    pthread_attr_destroy(&attr);
    if (!video_thread_ok)
        LOG("video rx: thread failed, video receive off");
}

// mu held: a new connection, or none. The video thread drops its streams on the new generation.
static void video_reset_locked(void)
{
    video_on = 0;
    pthread_mutex_lock(&vq_mu);
    vq_gen++;
    vq_count = 0;
    for (int i = 0; i < VMAP_MAX; i++) // the watched Go Live's own connection keeps its SSRCs
        if (strcmp(vmap[i].user, vst.user) != 0 || !vst.user[0])
            memset(&vmap[i], 0, sizeof vmap[i]);
    memcpy(vq_key, key, sizeof vq_key);
    vq_self_ssrc = my_ssrc;
    pthread_mutex_unlock(&vq_mu);
}

void vau_video_enable(int on)
{
    if (on)
        pthread_once(&video_once, video_start);
    const char *tb = getenv("DCORD_VIDEO_DECODE_TEST"), *fb = getenv("DCORD_VIDEO_FOCUS_BYPASS");
    atomic_store(&video_focus_bypass, (tb && atoi(tb) > 0) || (fb && atoi(fb) > 0)); // host runs: no app
    pthread_mutex_lock(&mu);
    video_on = on && attached && video_thread_ok; // SO_RCVBUF: voice.c udp_open, before connect
    pthread_mutex_unlock(&mu);
    LOG("video rx: %s", on ? (video_thread_ok ? "on" : "wanted, but unavailable") : "off");
}

void vau_video_map(const voice_video_user *u)
{
    if (!u || !u->user_id[0])
        return;
    vau_video_forget(u->user_id);
    uint32_t media[1 + VOICE_VIDEO_STREAMS], rtx[1 + VOICE_VIDEO_STREAMS];
    int n = 0;
    if (u->video_ssrc)
        media[n] = u->video_ssrc, rtx[n++] = u->rtx_ssrc;
    for (int i = 0; i < u->n_streams; i++)
        if (u->streams[i].ssrc != u->video_ssrc)
            media[n] = u->streams[i].ssrc, rtx[n++] = u->streams[i].rtx_ssrc;
    pthread_mutex_lock(&vq_mu);
    for (int i = 0, j = 0; i < n; i++) {
        while (j < VMAP_MAX && vmap[j].ssrc)
            j++;
        if (j == VMAP_MAX)
            break;
        snprintf(vmap[j].user, sizeof vmap[j].user, "%s", u->user_id);
        vmap[j].ssrc = media[i];
        vmap[j].rtx = rtx[i];
        vmap[j].frames = vmap[j].keyframes = 0;
    }
    pthread_mutex_unlock(&vq_mu);
}

void vau_video_forget(const char *user_id)
{
    pthread_mutex_lock(&vq_mu);
    for (int i = 0; user_id && i < VMAP_MAX; i++)
        if (vmap[i].ssrc && strcmp(vmap[i].user, user_id) == 0)
            memset(&vmap[i], 0, sizeof vmap[i]);
    pthread_mutex_unlock(&vq_mu);
}

int vau_video_user_stats(const char *user_id, unsigned *frames, unsigned *keyframes)
{
    int any = 0;
    *frames = *keyframes = 0;
    pthread_mutex_lock(&vq_mu);
    for (int i = 0; user_id && i < VMAP_MAX; i++)
        if (vmap[i].ssrc && strcmp(vmap[i].user, user_id) == 0) {
            any = 1;
            *frames += vmap[i].frames;
            *keyframes += vmap[i].keyframes;
        }
    pthread_mutex_unlock(&vq_mu);
    return any;
}

int vau_video_user_counters(const char *user_id, vau_video_counters *c)
{
    int any = 0;
    uint64_t total_us = 0;
    unsigned timed = 0;
    memset(c, 0, sizeof *c);
    pthread_mutex_lock(&vq_mu);
    for (int i = 0; user_id && i < VMAP_MAX; i++)
        if (vmap[i].ssrc && strcmp(vmap[i].user, user_id) == 0) {
            any = 1;
            c->packets += vmap[i].packets;
            c->frames += vmap[i].frames;
            c->keyframes += vmap[i].keyframes;
            c->decrypted += vmap[i].decrypted;
            c->keyframes_decrypted += vmap[i].keyframes_decrypted;
            c->decrypt_failures += vmap[i].decrypt_failures;
            c->invalid_nonce += vmap[i].invalid_nonce;
            c->dropped_before_key += vmap[i].dropped_before_key;
            if (vmap[i].last_error[0])
                snprintf(c->last_error, sizeof c->last_error, "%s", vmap[i].last_error);
            c->decoded += vmap[i].decoded;
            c->keyframes_decoded += vmap[i].keyframes_decoded;
            c->decode_errors += vmap[i].decode_errors;
            c->decode_dropped_before_key += vmap[i].decode_before_key;
            c->dropped_overload += vmap[i].dropped_overload;
            if (vmap[i].decode_timed) {
                c->decode_us_last = vmap[i].decode_us_last;
                c->width = vmap[i].width;
                c->height = vmap[i].height;
            }
            if (vmap[i].decode_us_max > c->decode_us_max)
                c->decode_us_max = vmap[i].decode_us_max;
            total_us += vmap[i].decode_us_total;
            timed += vmap[i].decode_timed;
            if (vmap[i].decode_error[0])
                snprintf(c->decode_error, sizeof c->decode_error, "%s", vmap[i].decode_error);
        }
    for (int i = 0; user_id && i < VDEC_SLOTS; i++)
        c->decoding |= vslots[i].used && strcmp(vslots[i].user, user_id) == 0;
    pthread_mutex_unlock(&vq_mu);
    c->decode_us_avg = timed ? (unsigned)(total_us / timed) : 0;
    const vau_video_source *src = atomic_load(&video_source);
    if (src && user_id && src->decoding(user_id))
        any = c->decoding = 1;
    return any;
}

int vau_video_latest_frame(const char *user_id, uint64_t after_seq, uint8_t *nv12, size_t cap,
                           vau_video_frame_info *info)
{
    int slot = -1;
    uint32_t ssrc = 0;
    const vau_video_source *src = atomic_load(&video_source);
    const int from_file = src && user_id ? src->latest(user_id, after_seq, nv12, cap, info) : -2;
    if (from_file != -2)
        return from_file;
    pthread_mutex_lock(&vq_mu);
    for (int i = 0; user_id && i < VDEC_SLOTS && slot < 0; i++)
        if (vslots[i].used && strcmp(vslots[i].user, user_id) == 0)
            slot = i, ssrc = vslots[i].ssrc;
    pthread_mutex_unlock(&vq_mu);
    if (slot < 0)
        return 0;
    // The ring outlives any owner; the tag check refuses it if another stream took the slot since.
    return vdec_ring_read(&vslots[slot].ring, ssrc, after_seq, nv12, cap, info);
}

// ---- a watched Go Live (voice_video.h) ---------------------------------------------------------

static void stream_free_locked(void) // mu held
{
    if (vst.vdave)
        daveDecryptorDestroy(vst.vdave);
    if (vst.adave)
        daveDecryptorDestroy(vst.adave);
    if (vst.dec)
        opus_decoder_destroy(vst.dec);
    vst.vdave = vst.adave = NULL;
    vst.dec = NULL;
    vst.on = vst.vkeyed = vst.akeyed = vst.plain_logged = 0;
    vst.fd = -1;
    vst.dave_version = -1;
    vst.audio_ssrc = 0;
    memset(&vst.fifo, 0, sizeof vst.fifo);
}

void vau_stream_attach(int fd, const uint8_t k[32], uint32_t self_ssrc, const char *streamer)
{
    pthread_once(&video_once, video_start);
    vau_stream_detach();
    pthread_mutex_lock(&mu);
    vst.fd = fd;
    memcpy(vst.key, k, sizeof vst.key);
    vst.counter = 0;
    vst.self_ssrc = self_ssrc;
    vst.packets = vst.audio = 0;
    snprintf(vst.streamer, sizeof vst.streamer, "%s", streamer);
    snprintf(vst.user, sizeof vst.user, "%c%.30s", SW_PREFIX, streamer);
    pthread_mutex_lock(&vq_mu);
    memcpy(vst_key_vq, k, sizeof vst_key_vq);
    pthread_mutex_unlock(&vq_mu);
    vst.on = video_thread_ok;
    pthread_mutex_unlock(&mu);
}

void vau_stream_detach(void)
{
    char user[VAU_ID];
    pthread_mutex_lock(&mu);
    snprintf(user, sizeof user, "%s", vst.user);
    stream_free_locked();
    vst.user[0] = 0;
    pthread_mutex_unlock(&mu);
    if (user[0])
        vau_video_forget(user);
    pthread_mutex_lock(&vq_mu);
    vst_gen++; // the video thread frees its reassembly and decoder
    pthread_mutex_unlock(&vq_mu);
}

void vau_stream_dave(int version, DAVEKeyRatchetHandle video, DAVEKeyRatchetHandle audio)
{
    pthread_mutex_lock(&mu);
    if (vst.on) {
        if (vst.dave_version != version)
            LOG("stream watch: DAVE version %d%s", version, version > 0 ? "" : " (the stream is not end-to-end encrypted)");
        vst.dave_version = version;
        if (!vst.vdave && version > 0)
            vst.vdave = daveDecryptorCreate();
        if (!vst.adave && version > 0)
            vst.adave = daveDecryptorCreate();
        if (video && vst.vdave) {
            daveDecryptorTransitionToKeyRatchet(vst.vdave, video);
            vst.vkeyed = 1;
        }
        if (audio && vst.adave) {
            daveDecryptorTransitionToKeyRatchet(vst.adave, audio);
            vst.akeyed = 1;
        }
    }
    pthread_mutex_unlock(&mu);
}

void vau_stream_map(const voice_video_user *u)
{
    voice_video_user m = *u;
    pthread_mutex_lock(&mu);
    const int ours = vst.on && !strcmp(u->user_id, vst.streamer);
    if (ours) {
        vst.audio_ssrc = u->audio_ssrc;
        snprintf(m.user_id, sizeof m.user_id, "%.31s", vst.user);
    }
    pthread_mutex_unlock(&mu);
    if (!ours)
        return; // another viewer's "no video"
    if (m.video_ssrc)
        m.video_ssrc ^= STREAM_SSRC;
    if (m.rtx_ssrc)
        m.rtx_ssrc ^= STREAM_SSRC;
    for (int i = 0; i < m.n_streams; i++) {
        m.streams[i].ssrc ^= STREAM_SSRC;
        if (m.streams[i].rtx_ssrc)
            m.streams[i].rtx_ssrc ^= STREAM_SSRC;
    }
    vau_video_map(&m);
}

void vau_stream_packet(const uint8_t *pkt, size_t n)
{
    if (n < 12 || n > VQ_PKT || (pkt[0] >> 6) != 2 || (pkt[1] >= 200 && pkt[1] <= 206))
        return;
    const unsigned pt = pkt[1] & 0x7f;
    if (pt != VAU_RTP_PT && video_off_now())
        return; // only the picture: no sound is ever dropped for the app's focus
    if (pt == VAU_RTP_PT) { // the shared game's or app's sound
        uint8_t opus[VAU_MAX_PKT];
        int16_t pcm[2 * VAU_FRAME];
        const uint32_t ssrc = (uint32_t)pkt[8] << 24 | (uint32_t)pkt[9] << 16 | (uint32_t)pkt[10] << 8 | pkt[11];
        pthread_mutex_lock(&mu);
        if (vst.on && !deaf && ssrc == vst.audio_ssrc && vst.dave_version >= 0 && (!vst.dave_version || vst.akeyed)) {
            const size_t m = vau_open_packet(vst.dave_version > 0 ? vst.adave : NULL, vst.key, pkt, n, opus, sizeof opus, NULL);
            if (m && !vst.dec)
                vst.dec = vau_decoder_new();
            if (m && vst.dec) {
                // Discord's clients send 20 ms; this console's own Go Live sends 10 ms frames.
                static int16_t part[2 * VAU_FRAME];
                static int have;
                const int got = opus_decode(vst.dec, opus, (opus_int32)m, pcm, VAU_FRAME, 0);
                if (got == VAU_FRAME) {
                    vau_fifo_push(&vst.fifo, pcm);
                    have = 0;
                    vst.audio++;
                } else if (got > 0) {
                    for (int i = 0; i < got; i++) {
                        part[2 * have] = pcm[2 * i];
                        part[2 * have + 1] = pcm[2 * i + 1];
                        if (++have == VAU_FRAME) {
                            vau_fifo_push(&vst.fifo, part);
                            have = 0;
                            vst.audio++;
                        }
                    }
                }
            }
        }
        pthread_mutex_unlock(&mu);
        return;
    }
    pthread_mutex_lock(&mu);
    const int on = vst.on;
    vst.packets += on != 0;
    pthread_mutex_unlock(&mu);
    pthread_mutex_lock(&vq_mu);
    if (on && vq) {
        if (vq_count == VQ_SLOTS) {
            st_vq_full++;
        } else {
            vq_pkt *q = &vq[(vq_head + vq_count) % VQ_SLOTS];
            q->len = (uint16_t)n;
            q->stream = 1;
            memcpy(q->b, pkt, n);
            vq_count++;
            st_vq_in++;
            pthread_cond_signal(&vq_cv);
        }
    }
    pthread_mutex_unlock(&vq_mu);
}

void vau_stream_on_view(void (*fn)(const char *)) { atomic_store(&stream_view_hook, fn); }
void vau_video_set_source(const vau_video_source *s) { atomic_store(&video_source, s); }

void vau_stream_note(const char *user, const char *state, const char *error)
{
    pthread_mutex_lock(&mu);
    if (user)
        snprintf(vst.streamer, sizeof vst.streamer, "%s", user);
    snprintf(vst.state, sizeof vst.state, "%s", state);
    snprintf(vst.error, sizeof vst.error, "%s", error ? error : "");
    pthread_mutex_unlock(&mu);
}

void vau_stream_get(vau_stream_info *o)
{
    memset(o, 0, sizeof *o);
    pthread_mutex_lock(&mu);
    snprintf(o->user, sizeof o->user, "%.23s", vst.streamer);
    snprintf(o->state, sizeof o->state, "%s", vst.state[0] ? vst.state : "idle");
    snprintf(o->error, sizeof o->error, "%s", vst.error);
    o->dave_version = vst.dave_version;
    o->packets = vst.packets;
    o->audio = vst.audio;
    pthread_mutex_unlock(&mu);
}

int vau_video_send_rtcp(const uint8_t *plain_rtcp, size_t len)
{
    uint8_t out[VQ_PKT];
    pthread_mutex_lock(&mu);
    int r = -1;
    if (attached && video_on && udp >= 0 && len + 20 <= sizeof out) {
        // The one transport counter of this connection: audio and RTCP never share a nonce.
        size_t n = voice_gcm_seal_rtcp(key, counter, plain_rtcp, len, out, sizeof out);
        if (n) {
            counter++;
            if (send(udp, out, n, 0) == (ssize_t)n)
                r = 0;
            else
                udp_error("send");
        }
    }
    pthread_mutex_unlock(&mu);
    return r;
}

static void peer_push(peer *p, const int16_t *stereo)
{
    st_fifo_full += p->fifo.count == VAU_FIFO;
    vau_fifo_push(&p->fifo, stereo);
}

// The packet's place in its sender's sequence. 0: late or a copy, its place was already played or filled. A hole of a
// few packets in running speech is filled first (Opus's in-band FEC for the last one, else its concealment): each lost
// packet used to take 20 ms out of the speaker's queue for good, until it was dry and stayed silent for two frames.
static int peer_order(peer *p, uint16_t sq, const uint8_t *opus, size_t m)
{
    const int d = (int16_t)(sq - p->seq);
    if (p->seq_ok && d <= 0 && d > -50 && now_ms() - p->heard_ms < 1000) {
        st_late_pkts++;
        return 0;
    }
    int lost = p->seq_ok && d > 1 && d <= 1 + 5 && p->fifo.primed ? d - 1 : 0;
    st_lost += (unsigned)lost;
    lost -= p->concealed < lost ? p->concealed : lost; // peer_pop made these up already
    int16_t pcm[2 * VAU_FRAME];
    for (; lost > 0 && p->fifo.count < VAU_FIFO - 1; lost--) {
        const int fec = lost == 1;
        if (opus_decode(p->dec, fec ? opus : NULL, fec ? (opus_int32)m : 0, pcm, VAU_FRAME, fec) != VAU_FRAME)
            break;
        peer_push(p, pcm);
        st_concealed++;
    }
    p->seq = sq;
    p->seq_ok = 1;
    p->concealed = 0;
    return 1;
}

// A speaker's next frame. In running speech a dry queue means a late packet: Opus continues the voice for up to
// CONCEAL_MAX frames (the last one fades out). When the packets come after all, the queue is that much longer.
static int peer_pop(peer *p, int16_t *stereo)
{
    if (p->fifo.primed && !p->fifo.count && p->dec && p->concealed < CONCEAL_MAX &&
        opus_decode(p->dec, NULL, 0, stereo, VAU_FRAME, 0) == VAU_FRAME) {
        if (++p->concealed == CONCEAL_MAX)
            for (int i = 0; i < 2 * VAU_FRAME; i++)
                stereo[i] = (int16_t)(stereo[i] * (VAU_FRAME - i / 2) / VAU_FRAME);
        st_concealed++;
        return 1;
    }
    return vau_fifo_pop(&p->fifo, stereo);
}

// A speaker's queue only grows: a late packet after a made-up frame (peer_pop), a burst after the engine was held
// more than 100 ms (engine_main starts again from now, the burst stays) each leave a frame more, kept until that
// speaker pauses. When a speaker's queue held more than TRIM_KEEP frames after every pop for TRIM_POPS pops, the
// frames above that were never needed against jitter: the oldest of them go (late audio dropped, not played late).
static void peer_trim(peer *p)
{
    if (!p->fifo.primed) {
        p->qwin = 0;
        return;
    }
    if (!p->qwin || p->fifo.count < p->qmin)
        p->qmin = p->fifo.count;
    if (++p->qwin < TRIM_POPS)
        return;
    if (p->qmin > TRIM_KEEP) {
        // The first frame cut is what follows the one just played: fading it into the frame that now comes next
        // leaves no step in the voice (a splice would click).
        const int cut = p->qmin - TRIM_KEEP;
        const int16_t *from = p->fifo.pcm[p->fifo.head];
        int16_t *to = p->fifo.pcm[(p->fifo.head + cut) % VAU_FIFO];
        for (int i = 0; i < VAU_FRAME; i++)
            for (int ch = 0; ch < 2; ch++)
                to[2 * i + ch] = (int16_t)((from[2 * i + ch] * (VAU_FRAME - i) + to[2 * i + ch] * i) / VAU_FRAME);
        p->fifo.head = (p->fifo.head + cut) % VAU_FIFO;
        p->fifo.count -= cut;
        st_trimmed += (unsigned)cut;
    }
    p->qwin = 0;
}

// Every UDP datagram waiting: transport open, decrypt, decode, queue for the mixer.
static void rx(void)
{
    uint8_t pkt[VAU_MAX_PKT], opus[VAU_MAX_PKT];
    int16_t pcm[2 * VAU_FRAME];
    int video = 0, i;
    for (i = 0; i < RX_AUDIO_BUDGET && udp >= 0; i++) {
        ssize_t n = recv(udp, pkt, sizeof pkt, 0);
        if (n < 0) {
            udp_error("receive");
            break;
        }
        media.datagrams++;
        if (n == 74 && pkt[0] == 0 && pkt[1] == 2) {
            media.probe_ok++;
            continue; // the answer to vau_probe: the path to the voice server works
        }
        // Video (only when negotiated) leaves before the audio path and outside its budget.
        if (video_on && attached && video < VIDEO_PER_TICK && video_take(pkt, (size_t)n)) {
            video++;
            media.video++;
            i--;
            continue;
        }
        if (n < 12 || deaf || !attached)
            continue;
        st_rx++;
        const int is_audio = (pkt[1] & 0x7f) == VAU_RTP_PT;
        media.rtcp += pkt[1] >= 200 && pkt[1] <= 206;
        media.audio_bad += is_audio; // taken back below once it opened
        uint32_t ssrc = (uint32_t)pkt[8] << 24 | (uint32_t)pkt[9] << 16 | (uint32_t)pkt[10] << 8 | pkt[11];
        peer *p = peer_by_ssrc(ssrc);
        size_t m = 0;
        if (!p && !(p = identify(ssrc, pkt, (size_t)n, opus, sizeof opus, &m))) {
            st_nopeer++;
            continue;
        }
        if (!m) {
            if (dave_version > 0) {
                if (!p->keyed)
                    peer_key(p);
                if (!p->keyed) {
                    st_nokey++;
                    continue;
                }
            }
            m = vau_open_packet(dave_version > 0 ? p->dave : NULL, key, pkt, (size_t)n, opus, sizeof opus, NULL);
            if (!m) {
                st_open_fail++;
                st_fail_ssrc = ssrc;
                snprintf(st_fail_user, sizeof st_fail_user, "%s", p->user);
                continue;
            }
        }
        media.audio_bad -= is_audio;
        media.audio_ok += is_audio && !is_silence(opus, m); // silence opens even with a broken DAVE group
        if (!p->dec && !(p->dec = vau_decoder_new()))
            continue;
        if (is_audio && !peer_order(p, (uint16_t)(pkt[2] << 8 | pkt[3]), opus, m))
            continue;
        if (opus_decode(p->dec, opus, (opus_int32)m, pcm, VAU_FRAME, 0) != VAU_FRAME)
            continue;
        peer_push(p, pcm);
        st_decoded++;
        p->heard_ms = now_ms();
        { // ovl38: how loud (the overlay's per-row level); 1920 samples, no more work than the copy
            int peak = 0;
            for (int k = 0; k < 2 * VAU_FRAME; k++) {
                const int a = pcm[k] < 0 ? -pcm[k] : pcm[k];
                peak = a > peak ? a : peak;
            }
            p->peak = peak;
        }
    }
    if (i >= RX_AUDIO_BUDGET)
        st_budget_hits++; // more waits: the next tick (20 ms) takes it, the socket keeps it meanwhile
}

// One mixed frame for a USB or Bluetooth headset, whose clock is not ours: one sample more or less in 960 (linear)
// when its queue has drifted low or high. Without it a fast headset empties the queue and the voice stops until
// 60 ms are there again; a slow one fills it, and then samples go at every push (a crackle).
// A tick without a voice still takes 20 ms from the queue: for `tail` ticks silence keeps it at its 60 ms, or the
// next words would start by waiting for it to fill. After the tail it runs empty (call_mix.h wants that).
static void ext_push(const int16_t *stereo, int voice, int tail)
{
    int16_t b[2 * (VAU_FRAME + 1)];
    int n = VAU_FRAME;
    pthread_mutex_lock(&ext_mu);
    const unsigned queued = ext_out.count;
    st_ext.dry += tail && st_ext.running && !ext_out.primed;
    st_ext.running = tail && ext_out.primed;
    if (!voice && (!tail || queued >= DS5_PCM_PREFILL)) {
        pthread_mutex_unlock(&ext_mu);
        return;
    }
    if (ext_out.primed) {
        n += queued < EXT_LOW ? 1 : queued > EXT_HIGH ? -1 : 0;
        st_ext.adjusted += n != VAU_FRAME;
        st_ext.min = queued < st_ext.min ? queued : st_ext.min;
        st_ext.max = queued > st_ext.max ? queued : st_ext.max;
    }
    for (int i = 0; i < n && n != VAU_FRAME; i++) {
        const int at = i * (VAU_FRAME - 1), k = at / (n - 1), f = at % (n - 1);
        for (int ch = 0; ch < 2; ch++) {
            const int a = stereo[2 * k + ch], z = k + 1 < VAU_FRAME ? stereo[2 * k + 2 + ch] : a;
            b[2 * i + ch] = (int16_t)(a + (z - a) * f / (n - 1));
        }
    }
    ds5_pcm_receive(&ext_out, (const uint8_t *)(n == VAU_FRAME ? stereo : b), (size_t)n * 4); // little endian
    pthread_mutex_unlock(&ext_mu);
}

// Mix every speaker's next frame at the call volume (prefs call_volume) and the Discord volume
// (prefs discord_volume, 0..100 %, the overlay's Voice settings), play it, and flush what the socket
// takes. Every output (app port, Bluetooth, USB, the controller) takes this one mix, so both apply
// everywhere; the game's own sound is not touched.
static void play(void)
{
    int32_t acc[2 * VAU_FRAME] = {0};
    int16_t f[2 * VAU_FRAME], out[2 * VAU_FRAME];
    int any = 0;
    // Each speaker has their own decoded FIFO (rx: ssrc -> peer -> user id), so the local
    // per-user volume and "mute for me" (user_audio.h) apply here, before the sum. A muted
    // user's frame is still popped, so their queue does not back up while muted.
    for (int i = 0; i < MAX_PEERS; i++)
        if (peers[i].used && peer_pop(&peers[i], f)) {
            peer_trim(&peers[i]);
            const int gain = ua_gain_q8(peers[i].user);
            if (gain > 0) {
                ua_mix_add(acc, f, 2 * VAU_FRAME, gain);
                any = 1;
            }
        }
    if (vst.on && vau_fifo_pop(&vst.fifo, f)) { // the watched Go Live's sound, at the streamer's volume
        const int gain = ua_gain_q8(vst.streamer);
        if (gain > 0) {
            ua_mix_add(acc, f, 2 * VAU_FRAME, gain);
            any = 1;
        }
    }
    const int volume = prefs_get("call_volume"); // 5 = as received
    if (any && volume != 5)
        for (int i = 0; i < 2 * VAU_FRAME; i++)
            acc[i] = acc[i] * volume / 5; // the limiter keeps headroom for the game
    if (any)
        ovl_gain_block(acc, 2 * VAU_FRAME, prefs_get("discord_volume")); // 100: unchanged (int64 math)
    vau_mix_out(acc, out); // silence also releases the limiter
    static int tail;
    tail = any ? EXT_TAIL_TICKS : tail > 0 ? tail - 1 : 0;
    if (engine_behind_ms > OUT_STALE_MS)
        st_stale_mixes += any; // late: dropped (see engine_behind_ms)
    else if (output_owner & (VAU_EXT_BT | VAU_EXT_REMOTE_PLAY | VAU_EXT_USB)) {
        ext_push(out, any, tail);
        if (any) {
            st_out_bytes += sizeof out;
            st_mixed++;
        }
    } else if (any && output_fd >= 0) {
        if (output_owner == ROUTE_CONTROLLER) // Only the controller worker; PS5 app output uses system volume.
            headset_volume_apply(&controller_volume, out, VAU_FRAME, 2, prefs_get("headset_volume"));
        out_push(out);
        st_mixed++;
    }
    out_flush();
}

static void keepalive(int64_t now)
{
    if (udp < 0 || now - last_ka_ms < KEEPALIVE_MS)
        return;
    uint8_t k[8] = {0};
    k[0] = (uint8_t)ka_counter;
    k[1] = (uint8_t)(ka_counter >> 8);
    k[2] = (uint8_t)(ka_counter >> 16);
    k[3] = (uint8_t)(ka_counter >> 24);
    ka_counter++;
    if (send(udp, k, sizeof k, 0) < 0)
        udp_error("keepalive");
    last_ka_ms = now;
}

// Moves the device's mic samples into the mic ring (bytes, as the app sends them).
static void read_ext_mic(void)
{
    if (!(input_owner & (VAU_EXT_BT | VAU_EXT_REMOTE_PLAY | VAU_EXT_USB)))
        return;
    uint8_t b[2 * 1024];
    for (;;) {
        pthread_mutex_lock(&ext_mu);
        int n = ext_mic_count < 1024 ? ext_mic_count : 1024;
        for (int i = 0; i < n; i++) {
            uint16_t v = (uint16_t)ext_mic[(ext_mic_head + i) % MIC_CAP];
            b[2 * i] = (uint8_t)v;
            b[2 * i + 1] = (uint8_t)(v >> 8);
        }
        ext_mic_head = (ext_mic_head + n) % MIC_CAP;
        ext_mic_count -= n;
        pthread_mutex_unlock(&ext_mu);
        if (!n)
            return;
        mic_push(b, 2 * (size_t)n);
        st_mic_bytes += 2u * (unsigned)n;
    }
}

// mu held. Both mute sources discard queued speech before another frame can leave.
static void mute_update(void)
{
    mic_wanted_update();
    if (mute || system_mute || deaf) {
        if (vad_on)
            speak_stop();
        onset_clear();
        vad.hang = onset_abandoned = 0;
        mic_count = 0;
        mic_skip = mic_carry >= 0 || mic_skip;
        mic_carry = -1;
    }
}

// The poller and mute requests take sys_mu around read, switch and apply, so the engine and
// voice.c always end on the console's value. Order: sys_mu, then mu or voice.c's lock.
static pthread_mutex_t sys_mu = PTHREAD_MUTEX_INITIALIZER;

// sys_mu held, mu not held (host checks call it directly).
static void system_mute_update(int muted)
{
    pthread_mutex_lock(&mu);
    int changed = system_mute != muted;
    system_mute = muted;
    if (changed)
        mute_update();
    pthread_mutex_unlock(&mu);
    // voice.c may take mu while holding its own lock; never notify under mu.
    if (changed) {
        LOG("voice audio: controller mute %s", muted ? "on" : "off");
        voice_set_system_mute(muted);
    }
}

#ifndef __PROSPERO__
// Deterministic host checks inject success/failure; no system mic exists on a host.
static int (*system_mute_set_hook)(int muted);
static int system_mute_readback = -1; // -1: the set takes; 0/1: the state the "console" reports after it
#endif

// Sets the console mute and confirms it by reading it back. The switch is only called when the
// state differs, so it is safe whether the console treats it as "set" or as "toggle"; a wrong
// mode mapping fails the read-back and the caller falls back to the Discord-only mute.
int vau_system_mute_set(int muted)
{
    muted = !!muted;
    pthread_mutex_lock(&sys_mu);
    int now = -1;
#ifdef __PROSPERO__
    sceUserServiceInitialize(NULL); // Already initialized is fine.
    int32_t user = -1;
    uint8_t status[8] = {0};
    int32_t rc = sceUserServiceGetForegroundUser(&user);
    if (rc == 0 && (rc = sceShellCoreUtilGetUmmStatus(user, status)) == 0)
        now = status[0] == 2;
    if (rc == 0 && now != muted && (rc = sceShellCoreUtilSwitchMicMute(user, muted ? 0 : 1)) == 0 &&
        (rc = sceShellCoreUtilGetUmmStatus(user, status)) == 0)
        now = status[0] == 2;
#else
    int rc = 0;
    now = system_mute;
    if (now != muted && (rc = system_mute_set_hook ? system_mute_set_hook(muted) : -1) == 0)
        now = system_mute_readback >= 0 ? system_mute_readback : muted;
#endif
    if (rc == 0)
        system_mute_update(now);
    LOG("voice audio: set controller mute %d rc=0x%x now %d", muted, (unsigned)rc, now);
    pthread_mutex_unlock(&sys_mu);
    return rc == 0 && now == muted ? 0 : -1;
}

static void system_mute_poll(void)
{
    static int64_t next;
    int64_t now = now_ms();
    if (now < next)
        return;
    next = now + 250;
    int muted = 0;
#ifdef __PROSPERO__
    static int initialized, logged;
    if (!initialized) {
        sceUserServiceInitialize(NULL); // Already initialized is fine.
        initialized = 1;
    }
#endif
    pthread_mutex_lock(&sys_mu); // read and apply together: a mute request can't land in between
#ifdef __PROSPERO__
    int32_t user = -1;
    uint8_t status[8] = {0};
    int32_t rc = sceUserServiceGetForegroundUser(&user);
    if (rc == 0)
        rc = sceShellCoreUtilGetUmmStatus(user, status);
    if (rc != 0) {
        if (!logged) {
            LOG("voice audio: UMM status failed rc=0x%x, keeping the last state", (unsigned)rc);
            logged = 1;
        }
        pthread_mutex_unlock(&sys_mu);
        return; // a failed read never unmutes
    }
    muted = status[0] == 2;
#endif
    system_mute_update(muted);
    pthread_mutex_unlock(&sys_mu);
}

static void tick(void)
{
    accept_client();
    check_pending();
    external_select();
    read_mic();
    relay_read();
    mic_silence_check();
    external_select();
    relay_tick();
    read_ext_mic();
    if (!attached) { // no call: the mic is not wanted
        mic_count = 0;
        return;
    }
    if (dave_dirty)
        refresh_keys();
    rx();
    if (!deaf)
        play();
    tx();
    keepalive(now_ms());
    stats(now_ms());
}

static void *engine_main(void *arg)
{
    (void)arg;
    int64_t next = now_ms();
    for (;;) {
        next += TICK_MS;
        int64_t left = next - now_ms();
        if (left > 0)
            usleep((useconds_t)left * 1000);
        else if (left < -100) // far behind (suspended): start again from now
            next = now_ms();
        const int late = left < -TICK_MS; // a whole tick behind: counted under mu below
        const int64_t behind = left < 0 ? -left : 0;
        system_mute_poll(); // IPC stays outside the audio mutex.
        const unsigned call = voice_call_id(); // Read voice intent outside mu (voice teardown takes mu).
        pthread_mutex_lock(&mu);
        st_late_ticks += (unsigned)late;
        engine_behind_ms = behind;
        tick();
        relay_notice_tick(call, now_ms());
        pthread_mutex_unlock(&mu);
    }
    return NULL;
}

static int listen_loopback(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 1) != 0) {
        close(fd);
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}

void vau_init(void)
{
    if (vau_speaking_fd() < 0)
        LOG("voice audio: SPEAKING wake pipe unavailable, using 20 ms polling");
    enc_opus = vau_encoder_new();
    if (!enc_opus)
        LOG("voice audio: Opus encoder failed, no audio");
    listen_fd = listen_loopback(VAU_PORT);
    usb_listen_fd = listen_loopback(VAU_USB_PORT);
    relay_listen_fd = listen_loopback(VOICE_RELAY_PORT);
    if (relay_listen_fd < 0) LOG("voice relay: listener unavailable port=%d", VOICE_RELAY_PORT);
    if (usb_listen_fd < 0)
        LOG("voice audio: USB PCM listener unavailable on 127.0.0.1:%d", VAU_USB_PORT);
    if (listen_fd < 0)
        LOG("voice audio: cannot listen on 127.0.0.1:%d (errno %d)", VAU_PORT, errno);
    else
        LOG("voice audio: listening on 127.0.0.1:%d", VAU_PORT);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    pthread_t th;
    if (pthread_create(&th, &attr, engine_main, NULL) != 0)
        LOG("voice audio: engine thread failed, no audio");
    pthread_attr_destroy(&attr);
}

void vau_lock(void)
{
    pthread_mutex_lock(&mu);
}

void vau_unlock(void)
{
    pthread_mutex_unlock(&mu);
}

void vau_attach(int fd, const uint8_t k[32], uint32_t ssrc, const char *self, int version)
{
    pthread_mutex_lock(&mu);
    // No session from before (its owner may destroy it), and no frame in the clear before
    // vau_dave_state hands over this connection's.
    session = NULL;
    dave_version = version;
    dave_ready = 0;
    udp_dead = 0;
    peers_clear();
    voice_limiter.gain = 0;
    if (encryptor)
        daveEncryptorDestroy(encryptor);
    encryptor = daveEncryptorCreate();
    if (encryptor) {
        daveEncryptorAssignSsrcToCodec(encryptor, ssrc, DAVE_CODEC_OPUS);
        daveEncryptorSetPassthroughMode(encryptor, false);
    }
    udp = fd;
    if (fd >= 0)
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    memcpy(key, k, sizeof key);
    my_ssrc = ssrc;
    snprintf(self_id, sizeof self_id, "%s", self ? self : "");
    attached = 1;
    mic_wanted_update();
    memset(&st_mic, 0, sizeof st_mic);
    st_at = now_ms();
    st_join_logged = 0;
    dave_dirty = 1;
    mic_state_reset();
    rtp_next_ms = 0;
    memset(&media, 0, sizeof media);
    last_ka_ms = now_ms();
    video_reset_locked(); // video is off until voice.c enables it for this connection
    pthread_mutex_unlock(&mu);
}

void vau_detach(void)
{
    pthread_mutex_lock(&mu);
    attached = 0;
    mic_wanted_update();
    udp = -1;
    session = NULL;
    dave_version = dave_ready = 0;
    peers_clear();
    if (encryptor)
        daveEncryptorDestroy(encryptor);
    encryptor = NULL;
    mic_state_reset();
    video_reset_locked();
    pthread_mutex_unlock(&mu);
}

void vau_media_counts(vh_counts *out)
{
    pthread_mutex_lock(&mu);
    *out = media;
    pthread_mutex_unlock(&mu);
}

// An IP discovery request on the call's socket: the server answers it whoever talks, so silence
// after it means the path is dead (voice_health.h).
void vau_probe(void)
{
    uint8_t req[74];
    pthread_mutex_lock(&mu);
    if (attached && udp >= 0) {
        voice_ip_discovery_request(req, my_ssrc);
        if (send(udp, req, sizeof req, 0) < 0)
            udp_error("probe");
    }
    pthread_mutex_unlock(&mu);
}

void vau_dave_state(DAVESessionHandle s, int version, int ready)
{
    pthread_mutex_lock(&mu);
    session = s;
    dave_version = version;
    dave_ready = ready;
    dave_dirty = 1;
    pthread_mutex_unlock(&mu);
}

void vau_set_flags(int m, int d)
{
    pthread_mutex_lock(&mu);
    mute = m;
    deaf = d;
    mute_update();
    pthread_mutex_unlock(&mu);
}

void vau_map_ssrc(uint32_t ssrc, const char *user_id)
{
    pthread_mutex_lock(&mu);
    if (ssrc && user_id && strcmp(user_id, self_id) != 0) {
        peer *p = NULL;
        for (int i = 0; i < MAX_PEERS && !p; i++)
            if (peers[i].used && strcmp(peers[i].user, user_id) == 0)
                p = &peers[i];
        for (int i = 0; i < MAX_PEERS && !p; i++)
            if (!peers[i].used)
                p = &peers[i];
        if (p) {
            if (!p->used)
                memset(&p->fifo, 0, sizeof p->fifo);
            p->used = 1;
            if (p->ssrc != ssrc)
                p->seq_ok = p->concealed = 0; // they reconnected: a new sequence (peer_order)
            p->ssrc = ssrc;
            snprintf(p->user, sizeof p->user, "%s", user_id);
        }
    }
    pthread_mutex_unlock(&mu);
}

void vau_expect_user(const char *user_id)
{
    pthread_mutex_lock(&mu);
    int known = !user_id || strcmp(user_id, self_id) == 0;
    for (int i = 0; i < MAX_PEERS && !known; i++)
        known = peers[i].used && strcmp(peers[i].user, user_id) == 0;
    for (int i = 0; i < MAX_PEERS && !known; i++)
        if (!peers[i].used) {
            memset(&peers[i].fifo, 0, sizeof peers[i].fifo);
            peers[i].used = 1;
            peers[i].ssrc = 0; // learned from op 5, or from their audio (identify)
            snprintf(peers[i].user, sizeof peers[i].user, "%s", user_id);
            known = 1;
        }
    pthread_mutex_unlock(&mu);
}

void vau_forget_user(const char *user_id)
{
    pthread_mutex_lock(&mu);
    for (int i = 0; user_id && i < MAX_PEERS; i++)
        if (peers[i].used && strcmp(peers[i].user, user_id) == 0)
            peer_free(&peers[i]);
    pthread_mutex_unlock(&mu);
}

int vau_take_speaking(int *speaking, uint32_t *ssrc, uint64_t *ticket)
{
    pthread_mutex_lock(&mu);
    int got = req_count > 0;
    if (got) {
        speak_req r = reqs[req_head];
        req_head = (req_head + 1) % REQ_CAP;
        req_count--;
        *speaking = r.speaking;
        *ssrc = r.ssrc;
        *ticket = r.ticket;
    }
    pthread_mutex_unlock(&mu);
    return got;
}

void vau_speaking_sent(uint64_t ticket)
{
    int64_t sent_ms = now_ms(); // Capture before waiting for the engine mutex.
    pthread_mutex_lock(&mu);
    pending_expire();
    if (attached && vad_on && ticket && ticket == start_ticket) {
        speaking_sent_ms = sent_ms;
        audio_ok = 1;
        start_ticket = 0;
        uint8_t scratch[VAU_MAX_PKT];
        pending_flush(scratch); // Release immediately, without waiting for another mic frame.
    }
    pthread_mutex_unlock(&mu);
}

int vau_speaking_pending(void)
{
    pthread_mutex_lock(&mu);
    int n = req_count;
    pthread_mutex_unlock(&mu);
    return n > 0;
}

int vau_speaking(char ids[][VAU_ID], int max)
{
    int n = 0;
    int64_t t = now_ms();
    pthread_mutex_lock(&mu);
    if (attached && max > 0 && t - last_self_ms <= SPEAK_MS) {
        snprintf(ids[n++], VAU_ID, "%s", self_id);
    }
    for (int i = 0; i < MAX_PEERS && n < max; i++)
        if (peers[i].used && peers[i].heard_ms && t - peers[i].heard_ms <= SPEAK_MS)
            snprintf(ids[n++], VAU_ID, "%s", peers[i].user);
    pthread_mutex_unlock(&mu);
    return n;
}

int vau_speaking_levels(char ids[][VAU_ID], int *peaks, int max)
{
    int n = 0;
    int64_t t = now_ms();
    pthread_mutex_lock(&mu);
    for (int i = 0; i < MAX_PEERS && n < max; i++)
        if (peers[i].used && peers[i].user[0] && peers[i].heard_ms && t - peers[i].heard_ms <= SPEAK_MS) {
            snprintf(ids[n], VAU_ID, "%s", peers[i].user);
            peaks[n++] = peers[i].peak;
        }
    pthread_mutex_unlock(&mu);
    return n;
}

// mu held. Automatic input deliberately follows the legacy output winner,
// including app mic behind a playback-only USB headset (even when BT is ready).
static int automatic_owner(unsigned unavailable)
{
    unsigned available = ext_available & ~unavailable;
    // A controller socket can stay parked after an explicit directional pick.
    // The controller (wired, or through Remote Play) beats a headset only when the user opted
    // in to controller audio: game sound follows the Output, so otherwise a controller a
    // broadcast took over would silence the headset the user connected.
    // parked: enable cv_usb_audio_enabled() and restore prefs reads to select controller transports.
    const int controller = cv_usb_audio_enabled() && prefs_get("controller_audio") == 1;
    return controller && audio_clients.controller.fd >= 0 ? ROUTE_CONTROLLER
           : controller && (available & VAU_EXT_REMOTE_PLAY) ? VAU_EXT_REMOTE_PLAY
           : (available & VAU_EXT_USB) ? VAU_EXT_USB
           : (available & VAU_EXT_BT) ? VAU_EXT_BT
           : cv_usb_audio_enabled() && (available & VAU_EXT_REMOTE_PLAY) ? VAU_EXT_REMOTE_PLAY : ROUTE_APP;
}

static int picked_owner(int choice, int input, int automatic, int *fallback)
{
    // parked: choice 2 aliases TV / Controller; restore its branch only with USB audio enabled.
    if (!cv_usb_audio_enabled() && choice == 2) choice = 1;
    int owner = choice == 1 ? ROUTE_APP
                : choice == 2 ? (audio_clients.controller.fd >= 0 ? ROUTE_CONTROLLER : VAU_EXT_REMOTE_PLAY)
                : choice == 3 ? VAU_EXT_BT : VAU_EXT_USB;
    int available = owner == ROUTE_APP ? route_client_dir(owner, input)->fd >= 0
                    : owner == ROUTE_CONTROLLER ? audio_clients.controller.fd >= 0
                    : (ext_available & (unsigned)owner) != 0;
    if ((input ? ext_no_mic : ext_no_speaker) & (unsigned)owner)
        available = 0;
    *fallback = choice != 0 && !available;
    return choice && available ? owner : automatic;
}

static void external_select(void)
{
    mic_wanted_update();
    // Read prefs here, never via a prefs notification while its mutex is held.
    // Call output and Call input are independent (audio_route.h): TV output with the controller
    // mic is speaker 1 + microphone 1 on the MAIN port, the pad is never taken over.
    audio_route route;
    audio_route_decide(prefs_get("audio_out_device"), prefs_get("audio_in_device"), prefs_get("speaker"),
                       prefs_get("discord_audio_target"), prefs_get("microphone"), &route);
    speaker_choice = route.speaker;
    microphone_choice = route.microphone;
    int output, input, next_output_fd, next_input_fd;
    pcm_client *next_input;
    for (;;) {
        int automatic = automatic_owner(ext_no_speaker);
        int mic_owner = automatic_owner(0);
        int automatic_input = (ext_no_mic & (unsigned)mic_owner) ? ROUTE_APP : mic_owner;
        output = picked_owner(speaker_choice, 0, automatic, &speaker_fallback);
        input = picked_owner(microphone_choice, 1, automatic_input, &microphone_fallback);
        next_input = route_client_dir(input, 1);
        if (next_input == &relay_client && next_input->mic_stale) {
            relay_discarding = 1;
            relay_read(); // Parse status, discard framed stale mic without raw alignment.
            relay_discarding = 0;
            relay_client.mic_stale = 0;
            // A partial old M frame must be discarded when its remainder arrives too.
            if (relay_parser.used && relay_parser.header[0] == 'M') relay_parser.header[0] = 0;
            continue; // Status or disconnect may have changed input availability.
        }
        if (next_input && next_input->fd >= 0 && next_input->mic_stale) {
            // Before resuming a retained socket, discard its unselected backlog.
            client_discard(next_input);
            client_flags();
            if (next_input->fd < 0)
                continue;
            next_input->mic_stale = 0;
        }
        break;
    }
    pcm_client *next_output = route_client(output);
    next_output_fd = next_output ? next_output->fd : -1;
    next_input_fd = next_input ? next_input->fd : -1;
    if (next_input != &relay_client)
        relay_client.mic_stale = 1;
    if (next_input != &audio_clients.app)
        audio_clients.app.mic_stale = 1;
    if (next_input != &audio_clients.controller)
        audio_clients.controller.mic_stale = 1;
    pthread_mutex_lock(&ext_mu);
    if (output != output_owner || next_output_fd != output_fd) {
        output_owner = output;
        output_fd = next_output_fd;
        external_buffers_reset();
    }
    if (input != input_owner || next_input_fd != input_fd) {
        input_owner = input;
        input_fd = next_input_fd;
        client_buffers_reset();
    }
    pthread_mutex_unlock(&ext_mu);
}

int vau_ext_acquire(vau_ext_owner owner)
{
    // parked: restore Remote Play admission only with controller USB audio enabled.
    if (!cv_usb_audio_enabled() && owner == VAU_EXT_REMOTE_PLAY) return 0;
    if (owner != VAU_EXT_BT && owner != VAU_EXT_REMOTE_PLAY && owner != VAU_EXT_USB)
        return 0;
    pthread_mutex_lock(&mu);
    ext_available |= (unsigned)owner;
    external_select();
    int selected = vau_ext_selected(owner);
    pthread_mutex_unlock(&mu);
    return selected;
}

void vau_ext_app_mic(vau_ext_owner owner, int on)
{
    if (owner != VAU_EXT_BT && owner != VAU_EXT_REMOTE_PLAY && owner != VAU_EXT_USB)
        return;
    pthread_mutex_lock(&mu);
    ext_no_mic = on ? ext_no_mic | (unsigned)owner : ext_no_mic & ~(unsigned)owner;
    external_select();
    pthread_mutex_unlock(&mu);
}

void vau_ext_app_speaker(vau_ext_owner owner, int on)
{
    if (owner != VAU_EXT_BT && owner != VAU_EXT_REMOTE_PLAY && owner != VAU_EXT_USB)
        return;
    pthread_mutex_lock(&mu);
    ext_no_speaker = on ? ext_no_speaker | (unsigned)owner : ext_no_speaker & ~(unsigned)owner;
    external_select();
    pthread_mutex_unlock(&mu);
}

void vau_ext_release(vau_ext_owner owner)
{
    if (owner != VAU_EXT_BT && owner != VAU_EXT_REMOTE_PLAY && owner != VAU_EXT_USB)
        return;
    pthread_mutex_lock(&mu);
    ext_available &= ~(unsigned)owner;
    ext_no_mic &= ~(unsigned)owner;
    ext_no_speaker &= ~(unsigned)owner;
    external_select();
    pthread_mutex_unlock(&mu);
}

int vau_ext_selected(vau_ext_owner owner)
{
    return vau_ext_selected_out(owner) || vau_ext_selected_in(owner);
}

int vau_ext_selected_out(vau_ext_owner owner)
{
    return owner != VAU_EXT_NONE && output_owner == (int)owner;
}

int vau_ext_selected_in(vau_ext_owner owner)
{
    return owner != VAU_EXT_NONE && input_owner == (int)owner;
}

int vau_ext_get(void)
{
    return (output_owner & 7) || (input_owner & 7);
}

void vau_ext_mic(vau_ext_owner owner, const int16_t *mono, size_t frames)
{
    pthread_mutex_lock(&ext_mu);
    if (owner == VAU_EXT_NONE || input_owner != (int)owner) {
        pthread_mutex_unlock(&ext_mu);
        return;
    }
    for (size_t i = 0; i < frames; i++) {
        ext_mic[(ext_mic_head + ext_mic_count) % MIC_CAP] = mono[i];
        if (ext_mic_count < MIC_CAP)
            ext_mic_count++;
        else
            ext_mic_head = (ext_mic_head + 1) % MIC_CAP; // behind: the oldest goes
    }
    pthread_mutex_unlock(&ext_mu);
}

size_t vau_ext_playback(vau_ext_owner owner, int16_t *stereo, size_t frames)
{
    pthread_mutex_lock(&ext_mu);
    size_t n = owner != VAU_EXT_NONE && output_owner == (int)owner
                   ? ds5_pcm_playback(&ext_out, stereo, frames) : 0;
    pthread_mutex_unlock(&ext_mu);
    return n;
}

int vau_app_connected(void)
{
    return app_client;
}

int vau_usb_connected(void)
{
    return usb_client;
}

int vau_controller_wanted(void)
{
    if (!cv_usb_audio_enabled()) return 0;
    pthread_mutex_lock(&mu);
    external_select();
    int want = speaker_choice == 2 || microphone_choice == 2
               || (prefs_get("controller_audio")
                   && (!speaker_choice || speaker_fallback || !microphone_choice || microphone_fallback));
    pthread_mutex_unlock(&mu);
    return want;
}

void vau_usb_release(void)
{
    pthread_mutex_lock(&mu);
    if (audio_clients.controller.fd >= 0)
        client_drop();
    pthread_mutex_unlock(&mu);
}

void vau_usb_pause(int on)
{
    pthread_mutex_lock(&mu);
    usb_paused = !!on;
    if (on && audio_clients.controller.fd >= 0)
        client_drop();
    pthread_mutex_unlock(&mu);
}

int vau_usb_blocked(void)
{
    return usb_paused || remote_play_reserved;
}

int vau_remote_play_reserve(void)
{
    pthread_mutex_lock(&mu);
    int acquired = !remote_play_reserved;
    if (acquired) {
        remote_play_reserved = 1;
        if (audio_clients.controller.fd >= 0)
            client_drop();
    }
    pthread_mutex_unlock(&mu);
    return acquired;
}

void vau_remote_play_release(int usb_joined)
{
    if (!usb_joined)
        return;
    pthread_mutex_lock(&mu);
    remote_play_reserved = 0;
    pthread_mutex_unlock(&mu);
}

int vau_remote_play_reserved(void)
{
    return remote_play_reserved;
}

static const char *route_name(int owner)
{
    return owner == ROUTE_CONTROLLER ? "controller"
           : owner == VAU_EXT_REMOTE_PLAY ? "remote_play"
           : owner == VAU_EXT_USB ? "usb_headset"
           : owner == VAU_EXT_BT ? "bluetooth" : "app";
}

void vau_routes(vau_route_status *speaker, vau_route_status *microphone)
{
    pthread_mutex_lock(&mu);
    external_select();
    *speaker = (vau_route_status){speaker_choice, route_name(output_owner), speaker_fallback};
    *microphone = (vau_route_status){microphone_choice, route_name(input_owner), microphone_fallback};
    pthread_mutex_unlock(&mu);
}

const char *vau_effective_owner(void)
{
    vau_route_status speaker, microphone;
    vau_routes(&speaker, &microphone);
    return speaker.effective;
}

int vau_relay_pick(int input)
{
    pthread_mutex_lock(&mu);
    if (relay_pick.pending) { pthread_mutex_unlock(&mu); return -1; }
    relay_pick.seq++;
    relay_pick.input = !!input;
    relay_pick.previous_overlay = prefs_get("overlay");
    relay_pick.pending = 1;
    relay_pick.result = "pending";
    relay_pick.deadline = now_ms() + 90000;
    LOG("voice relay: pick %u %s pending overlay=%d", relay_pick.seq,
        input ? "input" : "output", relay_pick.previous_overlay);
    prefs_set("overlay", 1);
    if (relay_client.fd >= 0) relay_pick_finish(1, "already connected");
    else if (overlay_reload() != 0) relay_pick_finish(0, "reload refused");
    else { LOG("voice relay: pick %u reload started", relay_pick.seq); }
    external_select();
    pthread_mutex_unlock(&mu);
    return 0;
}

void vau_relay_snapshot(vau_relay_status *status)
{
    pthread_mutex_lock(&mu);
    *status = (vau_relay_status){relay_client.fd >= 0, relay_pick.seq, relay_pick.input, relay_pick.result};
    pthread_mutex_unlock(&mu);
}
