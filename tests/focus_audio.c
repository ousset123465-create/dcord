// SPDX-License-Identifier: AGPL-3.0-or-later
// A call behind a game, through the real engine (src/voice_audio.c) on a simulated clock: losing the
// app's focus makes no audio call at all (no socket closed, no port opened or closed through the relay,
// no route moved), 60 s of voices still reach the relay (SceShellUI's AudioOut) and our mic still goes
// out, while every video decoder closes and video is dropped. Real Opus, real sealed RTP.
#undef NDEBUG
#include <assert.h>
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
static int closes;
static int sim_close(int fd)
{
    closes++;
    return (close)(fd);
}
#define clock_gettime(id, t) sim_clock(id, t)
#define close(fd) sim_close(fd)
#include "../src/voice_audio.c"
#undef clock_gettime
#undef close

#define PEER_SSRC 8124u
#define VIDEO_SSRC 8125u
static int net, app, shell; // the far ends: Discord's voice server, the app, the relay in SceShellUI
static const uint8_t tkey[32] = {1, 2, 3};
static OpusEncoder *their_enc;
static uint32_t net_counter;
static uint16_t net_seq;
static unsigned controls, sent_rtp, control_flags;
static unsigned long long play_bytes, play_heard;
static voice_relay_parser shell_parser;

static int accept_pair(int role)
{
    int fds[2];
    char k[CORE_KEY_LEN], ack[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    pending_fd = fds[0];
    pending_usb = role;
    pending_ms = now_ms();
    memset(k, '0', sizeof k);
    assert(send(fds[1], k, sizeof k, 0) == sizeof k);
    check_pending();
    assert(pending_fd == -1 && (!role || recv(fds[1], ack, 2, MSG_WAITALL) == 2));
    return fds[1];
}

static void net_send(unsigned pt, uint32_t ssrc, const uint8_t *b, size_t n)
{
    uint8_t plain[VAU_MAX_PKT], out[VAU_MAX_PKT];
    vau_rtp_header(plain, net_seq, net_seq * 960u, ssrc);
    net_seq++;
    plain[1] = (uint8_t)pt;
    memcpy(plain + 12, b, n);
    const size_t m = voice_gcm_seal(tkey, net_counter++, plain, 12 + n, out, sizeof out);
    assert(m && send(net, out, m, 0) == (ssize_t)m);
}

static int shell_frame(void *c, uint8_t type, uint8_t flags, const uint8_t *d, unsigned n)
{
    (void)c;
    if (type == 'C') { // what opens and closes AudioOut and AudioIn over there
        controls++;
        control_flags = flags;
    } else if (type == 'P') {
        play_bytes += n;
        play_heard += pcm_heard(d, n) ? n : 0;
    }
    return 1;
}

// 20 ms of call. mics: the app's mic 1 has a voice, 2 sends zeros; the relay's 4 has a voice (once asked to open).
static void step(int mics)
{
    int16_t tone[2 * VAU_FRAME], mono[VAU_FRAME], zero[VAU_FRAME] = {0};
    static unsigned phase;
    for (int i = 0; i < VAU_FRAME; i++, phase++)
        tone[2 * i] = tone[2 * i + 1] = mono[i] = (int16_t)(phase % 100 < 50 ? 4000 : -4000);
    uint8_t b[1000], junk[900] = {0x41};
    const int n = opus_encode(their_enc, tone, VAU_FRAME, b, sizeof b);
    assert(n > 0);
    net_send(VAU_RTP_PT, PEER_SSRC, b, (size_t)n);
    net_send(VRTP_PT_H264, VIDEO_SSRC, junk, sizeof junk); // video keeps arriving
    if (mics & 3)
        assert(send(app, mics & 1 ? mono : zero, sizeof mono, 0) == sizeof mono);
    if ((mics & 4) && (control_flags & 2)) {
        uint8_t f[4 + sizeof mono];
        voice_relay_header(f, 'M', 0, sizeof mono);
        memcpy(f + 4, mono, sizeof mono);
        assert(send(shell, f, sizeof f, 0) == sizeof f);
    }
    sim_ms += TICK_MS;
    pthread_mutex_lock(&mu);
    tick();
    pthread_mutex_unlock(&mu);
    int on;
    uint32_t ssrc;
    uint64_t ticket;
    while (vau_take_speaking(&on, &ssrc, &ticket))
        vau_speaking_sent(ticket); // voice.c: op 5 went out
    uint8_t in[8192];
    ssize_t r;
    while ((r = recv(net, in, sizeof in, MSG_DONTWAIT)) > 0)
        sent_rtp += r > 12 && (in[1] & 0x7f) == VAU_RTP_PT;
    while ((r = recv(shell, in, sizeof in, MSG_DONTWAIT)) > 0)
        assert(voice_relay_feed(&shell_parser, in, (size_t)r, shell_frame, NULL));
    assert(recv(app, in, sizeof in, MSG_DONTWAIT) <= 0); // playback goes to one place: the relay
    pthread_mutex_lock(&vq_mu);
    vq_count = 0; // the video thread is not running here
    pthread_mutex_unlock(&vq_mu);
}

static video_stream streams[3];
static int open_decoders(void)
{
    for (unsigned i = 0; i < 3; i++) {
        char who[12];
        snprintf(who, sizeof who, "%u", i + 11);
        streams[i].used = 1;
        streams[i].rx.ssrc = VIDEO_SSRC + i;
        if (!streams[i].dec)
            assert(!video_decoder_acquire(&streams[i], who, 1));
    }
    return vdec_open_count();
}

// So many seconds of call: every voice frame out, our mic out, and no audio call of any kind.
// focused: the heartbeat's value, -1 for no heartbeat.
static void undisturbed(const char *what, int seconds, int focused, int mics)
{
    const int closes0 = closes, out_fd0 = output_fd, in_fd0 = input_fd, out0 = output_owner, in0 = input_owner;
    const unsigned controls0 = controls, sent0 = sent_rtp, off0 = st_vq_off;
    const unsigned long long play0 = play_bytes, heard0 = play_heard;
    const int ticks = seconds * 1000 / TICK_MS;
    for (int i = 0; i < ticks; i++) {
        if (focused >= 0 && sim_ms % VFOCUS_BEAT_MS == 0)
            vau_video_focus_beat(focused);
        step(mics);
        video_focus_tick(streams, 3, now_ms());
    }
    const int calls = (closes - closes0) + (int)(controls - controls0);
    printf("  %-42s %2d s: played %4llu/%d frames (%llu with sound), mic packets sent %4u, video dropped %4u, "
           "decoders %d, audio calls %d\n",
           what, seconds, (play_bytes - play0) / OUT_FRAME_BYTES, ticks, (play_heard - heard0) / OUT_FRAME_BYTES,
           sent_rtp - sent0, st_vq_off - off0, vdec_open_count(), calls);
    assert(play_bytes - play0 == (unsigned long long)ticks * OUT_FRAME_BYTES && play_heard - heard0 == play_bytes - play0);
    assert(sent_rtp - sent0 == (unsigned)ticks);
    assert(calls == 0 && output_fd == out_fd0 && input_fd == in_fd0 && output_owner == out0 && input_owner == in0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    char dir[] = "/tmp/dcord-focus-XXXXXX";
    const unsigned char raw[32] = {0};
    assert(mkdtemp(dir) && core_key_make(dir, raw) == 0);
    prefs_load(dir, 1);
    int err, fds[2];
    their_enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &err);
    enc_opus = vau_encoder_new();
    assert(their_enc && enc_opus && socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
    net = fds[1];
    for (int i = 0; i < VDEC_SLOTS; i++)
        vdec_ring_init(&vslots[i].ring);
    vq = calloc(VQ_SLOTS, sizeof *vq);
    assert(vq);

    vau_attach(fds[0], tkey, 42, "900", 0);
    vau_set_flags(0, 0);
    vau_map_ssrc(PEER_SSRC, "222");
    video_on = 1;
    app = accept_pair(0);
    shell = accept_pair(2);
    vau_video_focus_beat(1);
    for (int i = 0; i < 100; i++) // two seconds in: the speaker's frames queued, our gate open
        step(1);
    assert(open_decoders() == 3 && control_flags == 1);

    undisturbed("app on screen", 5, 1, 1);
    assert(vdec_open_count() == 3);
    vau_video_focus_beat(0); // a game comes to the front
    undisturbed("behind a game (focused:false)", 60, 0, 1);
    assert(vdec_open_count() == 0 && vau_video_mode() == VMODE_OFF && st_vq_off >= 3000);
    vau_video_focus_beat(1);
    assert(open_decoders() == 3);
    undisturbed("back on screen", 5, 1, 1);
    undisturbed("no heartbeat (video closes after 5 s)", 60, -1, 1);
    assert(vdec_open_count() == 0 && video_focus.state == VFOCUS_LOST);

    // Behind the game the app's mic turns to zeros: the relay's takes over by itself, with one control.
    const unsigned c0 = controls;
    vau_video_focus_beat(0);
    for (int i = 0; i < 125; i++)
        step(2 | 4);
    assert(app_silent && controls == c0 + 1 && control_flags == 3 && input_fd == relay_client.fd);
    undisturbed("app's mic silent, the relay's used", 60, 0, 2 | 4);
    undisturbed("back on screen, both have sound: no switch", 10, 1, 1 | 4);
    for (int i = 0; i < 100; i++) // the relay's goes dead instead: back to the app's
        step(1);
    assert(!app_silent && control_flags == 1 && input_fd == audio_clients.app.fd);
    undisturbed("relay's mic dead, the app's used again", 5, 1, 1);
    vau_video_focus_beat(0); // the app is frozen by the game: no bytes at all
    for (int i = 0; i < 60; i++)
        step(4);
    assert(control_flags == 3 && input_fd == relay_client.fd);
    undisturbed("app frozen, the relay's mic used", 60, -1, 4);

    // Muted: no mic, the voices go on.
    vau_set_flags(1, 0);
    const unsigned long long p0 = play_bytes;
    for (int i = 0; i < 100; i++)
        step(2);
    assert(play_bytes - p0 == 100ull * OUT_FRAME_BYTES && !(control_flags & 2));
    puts("focus audio: losing focus makes 0 audio calls, voices and mic go on for 60 s, video decoders close. All passed");
    return 0;
}
