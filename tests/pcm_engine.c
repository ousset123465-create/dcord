// SPDX-License-Identifier: AGPL-3.0-or-later
// Real engine sockets: authenticated priority and legacy-client lifetime.
#include "../src/core_key.h"
#include "../src/voice_audio.h"
#include "../src/ws.h"
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// Include the real engine to exercise its parser/routing and force partial writes.
// Deterministic checks run before vau_init() starts the engine thread.
static ssize_t engine_send(int fd, const void *bytes, size_t count, int flags);
static int engine_encode(OpusEncoder *encoder, const opus_int16 *pcm, int frames,
                         unsigned char *data, opus_int32 max_bytes);
#define notify_call_audio engine_notify_call_audio
#define overlay_reload engine_overlay_reload
#define overlay_state engine_overlay_state
#define send engine_send
#define opus_encode engine_encode
#include "../src/voice_audio.c"
#undef opus_encode
#undef send
#undef overlay_reload
#undef overlay_state
#undef notify_call_audio
static int reload_result, reload_calls, call_audio_notices;
void engine_notify_call_audio(void) { ++call_audio_notices; }
static const char *test_overlay_state = "reloading";
int engine_overlay_reload(void) { ++reload_calls; return reload_result; }
const char *engine_overlay_state(void) { return test_overlay_state; }

static int partial_fd = -1;
static size_t partial_left;
static int capture_fd = -1, encoded_count, packet_count;
static int16_t encoded_pcm[64][VAU_FRAME];
static vau_rtp sent_rtp[64];

static int engine_encode(OpusEncoder *encoder, const opus_int16 *pcm, int frames,
                         unsigned char *data, opus_int32 max_bytes)
{
    if (capture_fd >= 0) {
        assert(frames == VAU_FRAME && encoded_count < 64);
        memcpy(encoded_pcm[encoded_count++], pcm, sizeof encoded_pcm[0]);
    }
    return opus_encode(encoder, pcm, frames, data, max_bytes);
}

static ssize_t engine_send(int fd, const void *bytes, size_t count, int flags)
{
    if (fd == capture_fd && capture_fd >= 0) {
        uint8_t plain[VAU_MAX_PKT];
        size_t n = voice_gcm_open(key, bytes, count, plain, sizeof plain);
        assert(packet_count < 64 && n > 0);
        assert(vau_rtp_parse(plain, n, &sent_rtp[packet_count++]) == 0);
        return (ssize_t)count;
    }
    if (fd == partial_fd) {
        if (!partial_left) {
            errno = EAGAIN;
            return -1;
        }
        if (count > partial_left)
            count = partial_left;
    }
    ssize_t n = send(fd, bytes, count, flags);
    if (fd == partial_fd && n > 0)
        partial_left -= (size_t)n;
    return n;
}

static void onset_frame(int value)
{
    int16_t pcm[VAU_FRAME];
    uint8_t scratch[VAU_MAX_PKT];
    for (int i = 0; i < VAU_FRAME; i++)
        pcm[i] = (int16_t)(i % 2 ? value : -value);
    mic_frame(pcm, scratch);
}

static uint64_t take_start(void)
{
    int speaking;
    uint32_t ssrc;
    uint64_t ticket;
    assert(vau_take_speaking(&speaking, &ssrc, &ticket));
    assert(speaking == 1 && ssrc == my_ssrc && ticket != 0);
    assert(!audio_ok); // Taking a request does not mean its websocket send succeeded.
    return ticket;
}

static void assert_encoded(int index, int value)
{
    assert(index < encoded_count);
    for (int i = 0; i < VAU_FRAME; i++)
        assert(encoded_pcm[index][i] == (i % 2 ? value : -value));
}

static void speech_onsets(void)
{
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
    capture_fd = fds[0];
    const uint8_t transport_key[32] = {0};
    enc_opus = vau_encoder_new();
    assert(enc_opus && prefs_get("mic_gain") == 5);
    assert(prefs_set("mic_agc", 0) == 0); // these checks follow exact samples through
    vau_attach(fds[0], transport_key, 42, "self", 0);
    vau_set_flags(0, 0);

    // Ring wrap keeps the latest subthreshold frames, oldest first.
    for (int i = 1; i <= VAU_PREROLL_FRAMES + 2; i++)
        onset_frame(i);
    assert(pre_count == VAU_PREROLL_FRAMES && !pending_count && !encoded_count);
    seq = UINT16_MAX - 2;
    ts = UINT32_MAX - 2 * VAU_FRAME;
    onset_frame(1000);
    uint64_t ticket = take_start();
    onset_frame(2000);
    onset_frame(3000); // Frames arriving during the websocket send are held too.
    int expected = VAU_PREROLL_FRAMES + 3;
    assert(pending_count == expected && !encoded_count && !packet_count);
    uint16_t first_seq = seq;
    uint32_t first_ts = ts;
    // Simulate 140 ms in flight: this must not advance RTP over the queued audio.
    speech_trip_ms -= 140;
    rtp_next_ms -= 140;
    vau_speaking_sent(ticket);
    assert(audio_ok && !pending_count && encoded_count == expected && packet_count == expected);
    for (int i = 0; i < VAU_PREROLL_FRAMES; i++)
        assert_encoded(i, i + 3);
    for (int i = 0; i < 3; i++)
        assert_encoded(VAU_PREROLL_FRAMES + i, (i + 1) * 1000);
    onset_frame(4000);
    assert_encoded(expected, 4000);
    assert(packet_count == expected + 1);
    for (int i = 0; i < packet_count; i++) {
        assert(sent_rtp[i].seq == (uint16_t)(first_seq + i));
        assert(sent_rtp[i].ts == first_ts + (uint32_t)i * VAU_FRAME);
    }
    assert(!onset_log); // Timing log emitted once, on the first successful audio send.

    // Natural close retains the closing frame for the next onset, without replaying hang audio.
    vad.hang = 1;
    onset_frame(10);
    assert(!vad_on && !audio_ok && pre_count == 1 && !pending_count);
    vau_attach(fds[0], transport_key, 42, "self", 0);
    assert(!pre_count && !vad.hang);
    encoded_count = packet_count = 0;

    // No pre-roll yet: preserve the first VAU_PENDING_FRAMES pending frames; overflow stays bounded.
    for (int i = 0; i < VAU_PENDING_FRAMES + 4; i++) {
        onset_frame(1000 + i);
        assert(pending_count <= VAU_PENDING_FRAMES);
    }
    assert(pending_count == VAU_PENDING_FRAMES && !encoded_count);
    ticket = take_start();
    vau_speaking_sent(ticket);
    assert(encoded_count == VAU_PENDING_FRAMES && packet_count == VAU_PENDING_FRAMES);
    for (int i = 0; i < VAU_PENDING_FRAMES; i++)
        assert_encoded(i, 1000 + i);

    // A stopped/disconnected sender discards PCM, VAD hang and requests. Even a new
    // attachment with the same SSRC must not accept the old in-flight confirmation.
    vau_attach(fds[0], transport_key, 42, "self", 0);
    encoded_count = packet_count = 0;
    onset_frame(1000);
    ticket = take_start();
    onset_frame(2000);
    vau_detach();
    assert(!pending_count && !pre_count && !vad.hang && !vau_speaking_pending());
    vau_speaking_sent(ticket);
    assert(!audio_ok && !packet_count);
    vau_attach(fds[0], transport_key, 42, "self", 0);
    onset_frame(3000);
    uint64_t fresh_ticket = take_start();
    vau_speaking_sent(ticket);
    assert(!audio_ok && pending_count == 1 && !packet_count);
    vau_speaking_sent(fresh_ticket);
    assert(packet_count == 1 && encoded_count == 1);
    assert_encoded(0, 3000);

    // A hung websocket send expires without fresh mic data or repeated VAD trips.
    vau_attach(fds[0], transport_key, 42, "self", 0);
    encoded_count = packet_count = 0;
    onset_frame(1000);
    ticket = take_start();
    speech_trip_ms -= VAU_SPEAK_WAIT_MS;
    tx();
    assert(!pending_count && onset_abandoned && !audio_ok);
    vau_speaking_sent(ticket);
    onset_frame(2000);
    assert(!pending_count && !encoded_count && !packet_count && !vad_on);
    vad.hang = 1;
    mic_last_ms = now_ms() - MIC_GAP_MS - 1;
    tx(); // Missing mic input still ages out the abandoned utterance's hang time.
    assert(!onset_abandoned && pre_count == 1);

    // Mute also discards a queued onset before its confirmation arrives.
    onset_frame(1000);
    // Skip the expired utterance's queued stop request first.
    int speaking;
    uint32_t ssrc;
    uint64_t discarded;
    assert(vau_take_speaking(&speaking, &ssrc, &discarded) && speaking == 0);
    ticket = take_start();
    vau_set_flags(1, 0);
    vau_speaking_sent(ticket);
    assert(!pending_count && !pre_count && !packet_count && !audio_ok);
    vau_detach();
    opus_encoder_destroy(enc_opus);
    enc_opus = NULL;
    capture_fd = -1;
    close(fds[0]);
    close(fds[1]);
}

static void speaking_wakeup(void)
{
    int fd = vau_speaking_fd();
    assert(fd >= 0);
    assert((fcntl(fd, F_GETFL, 0) & O_NONBLOCK) != 0);
    assert((fcntl(wake_pipe[1], F_GETFL, 0) & O_NONBLOCK) != 0);
    mic_state_reset();
    struct pollfd wake = {.fd = fd, .events = POLLIN};
    assert(poll(&wake, 1, 0) == 0);
    req_push(1);
    assert(vau_speaking_pending() && poll(&wake, 1, 0) == 1);

    // The actual websocket wait sees the queued request without its 1 s timeout,
    // even though the network socket has received nothing.
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    ws_conn ws = {0};
    mbedtls_ssl_init(&ws.tls.ssl);
    ws.tls.net.fd = fds[0];
    int64_t began = now_ms();
    assert(ws_recv_wake(&ws, 1000, fd) == 0);
    assert(now_ms() - began < 500);
    vau_speaking_drain();
    assert(poll(&wake, 1, 0) == 0 && vau_speaking_pending());
    (void)take_start(); // Draining wakes must not consume the SPEAKING request.

    // A full pipe must never block req_push. One drain removes every wake byte.
    char bytes[1024] = {0};
    ssize_t n;
    do {
        n = write(wake_pipe[1], bytes, sizeof bytes);
    } while (n > 0 || (n < 0 && errno == EINTR));
    assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
    req_push(0);
    assert(vau_speaking_pending());
    vau_speaking_drain();
    assert(poll(&wake, 1, 0) == 0);
    mic_state_reset();
    mbedtls_ssl_free(&ws.tls.ssl);
    close(fds[0]);
    close(fds[1]);
}

static int accept_pair(int usb)
{
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(pending_fd == -1);
    pending_fd = fds[0];
    pending_usb = usb;
    char key[CORE_KEY_LEN];
    memset(key, '0', sizeof key);
    assert(send(fds[1], key, sizeof key, 0) == sizeof key);
    check_pending();
    assert(pending_fd == -1);
    if (usb && (usb != 2 || relay_client.fd == fds[0])) {
        char ack[2];
        assert(recv(fds[1], ack, sizeof ack, MSG_WAITALL) == 2 && memcmp(ack, "OK", 2) == 0);
    }
    return fds[1];
}

static void external_routes(void)
{
    assert(prefs_set("controller_audio", 1) == 0);
    assert(!strcmp(vau_effective_owner(), "app"));
    int app = accept_pair(0);
    const int16_t mono[] = {1000, 2000, 3000, 4000};
    assert(vau_ext_acquire(VAU_EXT_BT));
    assert(!strcmp(vau_effective_owner(), "bluetooth"));
    vau_ext_mic(VAU_EXT_BT, mono, 4);
    // Failed/other-user Remote Play exit neither releases BT nor clears its ring.
    vau_ext_release(VAU_EXT_REMOTE_PLAY);
    assert(vau_ext_get() && ext_mic_count == 4);
    assert(send(app, mono, sizeof mono, 0) == sizeof mono);
    read_mic();
    assert(mic_count == 0); // App mic is suppressed while BT owns the route.

    int usb = accept_pair(1);
    assert(!strcmp(vau_effective_owner(), "controller"));
    assert(!vau_ext_acquire(VAU_EXT_BT)); // BT yields selection, remains available.
    vau_ext_mic(VAU_EXT_BT, mono, 4);
    assert(ext_mic_count == 0); // A cached BT callback cannot feed USB's mic.
    assert(send(usb, mono, sizeof mono, 0) == sizeof mono);
    read_mic();
    assert(mic_count == 4); // USB PCM still outranks the registered external route.
    vau_ext_release(VAU_EXT_BT); // Headset disconnects while USB is selected.
    vau_usb_release();
    assert(!vau_ext_get() && !vau_usb_connected() && vau_app_connected());
    assert(send(app, mono, sizeof mono, 0) == sizeof mono);
    read_mic();
    assert(mic_count == 4);
    for (int i = 0; i < 4; ++i)
        assert(mic[(mic_head + i) % MIC_CAP] == mono[i]); // App mic is live again.
    close(usb);

    assert(vau_ext_acquire(VAU_EXT_BT));
    usb = accept_pair(1);
    assert(!vau_ext_acquire(VAU_EXT_BT));
    vau_usb_release(); // Connected BT resumes without waiting for another tick.
    assert(vau_ext_acquire(VAU_EXT_BT));
    close(usb);

    // Without controller audio opted in a connected headset keeps the Output.
    assert(prefs_set("controller_audio", 0) == 0);
    assert(!vau_ext_acquire(VAU_EXT_REMOTE_PLAY) && !strcmp(vau_effective_owner(), "bluetooth"));
    vau_ext_release(VAU_EXT_REMOTE_PLAY);
    assert(prefs_set("controller_audio", 1) == 0);
    assert(vau_ext_acquire(VAU_EXT_REMOTE_PLAY));
    assert(!strcmp(vau_effective_owner(), "remote_play"));
    // BT release between RP acquire and setting holding cannot clear RP's route.
    vau_ext_release(VAU_EXT_BT);
    assert(vau_ext_get() && output_owner == VAU_EXT_REMOTE_PLAY);
    assert(!vau_ext_acquire(VAU_EXT_BT));
    vau_ext_mic(VAU_EXT_BT, mono, 4);
    assert(ext_mic_count == 0);
    vau_ext_mic(VAU_EXT_REMOTE_PLAY, mono, 4);
    assert(ext_mic_count == 4);
    int16_t stereo[2 * DS5_PCM_PREFILL];
    for (size_t i = 0; i < sizeof stereo / sizeof stereo[0]; ++i)
        stereo[i] = 1234;
    ds5_pcm_receive(&ext_out, (const uint8_t *)stereo, sizeof stereo);
    assert(vau_ext_playback(VAU_EXT_BT, stereo, 1) == 0);
    assert(ext_out.count == DS5_PCM_PREFILL);
    assert(vau_ext_playback(VAU_EXT_REMOTE_PLAY, stereo, 1) == 1 && stereo[0] == 1234);
    vau_ext_release(VAU_EXT_REMOTE_PLAY);
    assert(output_owner == VAU_EXT_BT && ext_mic_count == 0 && ext_out.count == 0);
    vau_ext_release(VAU_EXT_BT);
    assert(!vau_ext_get());
    // USB headsets precede BT; Remote Play keeps its existing precedence.
    assert(vau_ext_acquire(VAU_EXT_BT));
    assert(vau_ext_acquire(VAU_EXT_USB));
    assert(vau_ext_selected(VAU_EXT_USB) && !vau_ext_selected(VAU_EXT_BT));
    assert(!strcmp(vau_effective_owner(), "usb_headset"));
    vau_ext_mic(VAU_EXT_USB, mono, 4);
    assert(ext_mic_count == 4);
    vau_ext_release(VAU_EXT_BT); // Only BT's acquisition goes away.
    assert(vau_ext_selected(VAU_EXT_USB) && ext_mic_count == 4);
    assert(!vau_ext_acquire(VAU_EXT_BT));
    vau_ext_app_mic(VAU_EXT_USB, 1); // Playback-only DAC uses app mic.
    assert(ext_mic_count == 0);
    vau_ext_mic(VAU_EXT_USB, mono, 4);
    assert(ext_mic_count == 0);
    assert(send(app, mono, sizeof mono, 0) == sizeof mono);
    read_mic();
    assert(mic_count == 4);
    vau_ext_app_mic(VAU_EXT_USB, 0);
    assert(mic_count == 0);
    vau_ext_mic(VAU_EXT_BT, mono, 4);
    assert(ext_mic_count == 0);
    vau_ext_mic(VAU_EXT_USB, mono, 4);
    assert(ext_mic_count == 4);
    ds5_pcm_receive(&ext_out, (const uint8_t *)stereo, sizeof stereo);
    assert(vau_ext_playback(VAU_EXT_BT, stereo, 1) == 0);
    assert(vau_ext_playback(VAU_EXT_USB, stereo, 1) == 1);
    usb = accept_pair(1);
    assert(!vau_ext_selected(VAU_EXT_USB) && !strcmp(vau_effective_owner(), "controller"));
    vau_ext_mic(VAU_EXT_USB, mono, 4);
    assert(ext_mic_count == 0);
    vau_usb_release();
    close(usb);
    assert(vau_ext_selected(VAU_EXT_USB)); // Resumes without a worker tick.
    assert(vau_ext_acquire(VAU_EXT_REMOTE_PLAY));
    assert(!vau_ext_selected(VAU_EXT_USB));
    vau_ext_release(VAU_EXT_USB); // Cannot release RP's acquisition.
    assert(vau_ext_selected(VAU_EXT_REMOTE_PLAY));
    assert(!vau_ext_acquire(VAU_EXT_USB));
    vau_ext_release(VAU_EXT_REMOTE_PLAY);
    assert(vau_ext_selected(VAU_EXT_USB));
    vau_ext_release(VAU_EXT_USB);
    assert(vau_ext_selected(VAU_EXT_BT));
    vau_ext_release(VAU_EXT_BT);
    assert(!vau_ext_get());
    client_drop();
    close(app);
    assert(prefs_set("controller_audio", 0) == 0);
}

// Characterize the legacy coupled route with controller Automatic opted in.
// In particular a playback-only USB headset uses app input, even with BT present.
static void automatic_routes(void)
{
    assert(prefs_set("controller_audio", 1) == 0);
    const vau_ext_owner owners[] = {VAU_EXT_BT, VAU_EXT_REMOTE_PLAY, VAU_EXT_USB};
    for (unsigned available = 0; available < 8; ++available)
        for (int controller = 0; controller < (cv_usb_audio_enabled() ? 2 : 1); ++controller)
            for (int playback_only = 0; playback_only < 2; ++playback_only) {
                int app = accept_pair(0), usb = controller ? accept_pair(1) : -1;
                for (unsigned i = 0; i < 3; ++i)
                    if (available & (1u << i))
                        (void)vau_ext_acquire(owners[i]);
                if (playback_only)
                    vau_ext_app_mic(VAU_EXT_USB, 1);
                vau_ext_owner external = available & 4 ? VAU_EXT_USB
                                         : available & 1 ? VAU_EXT_BT : VAU_EXT_NONE;
                const char *output = controller ? "controller"
                                     : external == VAU_EXT_REMOTE_PLAY ? "remote_play"
                                     : external == VAU_EXT_USB ? "usb_headset"
                                     : external == VAU_EXT_BT ? "bluetooth" : "app";
                assert(!strcmp(vau_effective_owner(), output));
                const int16_t app_pcm[] = {11, 12}, usb_pcm[] = {21, 22};
                const int16_t ext_pcm[] = {31, 32};
                assert(send(app, app_pcm, sizeof app_pcm, 0) == sizeof app_pcm);
                if (controller)
                    assert(send(usb, usb_pcm, sizeof usb_pcm, 0) == sizeof usb_pcm);
                for (unsigned i = 0; i < 3; ++i)
                    vau_ext_mic(owners[i], ext_pcm, 2);
                read_mic();
                read_ext_mic();
                int app_mic = !external || (external == VAU_EXT_USB && playback_only);
                const int16_t *expected = controller ? usb_pcm : app_mic ? app_pcm : ext_pcm;
                assert(mic_count == 2);
                assert(mic[mic_head] == expected[0] && mic[(mic_head + 1) % MIC_CAP] == expected[1]);

                int16_t stereo[2 * DS5_PCM_PREFILL] = {0};
                ds5_pcm_receive(&ext_out, (const uint8_t *)stereo, sizeof stereo);
                for (unsigned i = 0; i < 3; ++i)
                    if (controller || owners[i] != external) {
                        assert(!vau_ext_playback(owners[i], stereo, 1));
                        assert(ext_out.count == DS5_PCM_PREFILL);
                    }
                if (!controller && external)
                    assert(vau_ext_playback(external, stereo, 1) == 1);
                for (unsigned i = 0; i < 3; ++i)
                    vau_ext_release(owners[i]);
                if (controller) {
                    vau_usb_release();
                    close(usb);
                }
                client_drop();
                close(app);
                client_buffers_reset();
                external_buffers_reset();
            }
    assert(prefs_set("controller_audio", 0) == 0);
}

static void route_picks(int speaker, int microphone)
{
    assert(prefs_set("speaker", speaker) == 0);
    assert(prefs_set("microphone", microphone) == 0);
    external_select();
}

static void route_status(int speaker, const char *output, int output_fallback,
                         int microphone, const char *input, int input_fallback)
{
    vau_route_status out, in;
    vau_routes(&out, &in);
    assert(out.choice == (speaker == 2 ? 1 : speaker) && !strcmp(out.effective, output) && out.fallback == output_fallback);
    assert(in.choice == (microphone == 2 ? 1 : microphone) && !strcmp(in.effective, input) && in.fallback == input_fallback);
    assert(!strcmp(vau_effective_owner(), output));
}

static void retained_controller_routes(void)
{
    int app = accept_pair(0);
    assert(prefs_set("controller_audio", 0) == 0);
    (void)vau_ext_acquire(VAU_EXT_USB);
    vau_ext_app_mic(VAU_EXT_USB, 1); // Playback-only DAC.
    route_picks(0, 2); // Explicit controller input launches its retained worker.
    int controller = accept_pair(1);
    route_status(0, "usb_headset", 0, 2, "controller", 0);
    route_picks(2, 0); // Explicit output still works without Automatic opt-in.
    route_status(2, "controller", 0, 0, "app", 0);
    route_picks(0, 1); // Switching away leaves the controller socket connected.
    route_status(0, "usb_headset", 0, 1, "app", 0);
    assert(vau_usb_connected());
    route_picks(0, 0);
    route_status(0, "usb_headset", 0, 0, "app", 0);
    assert(prefs_set("controller_audio", 1) == 0);
    route_status(0, "controller", 0, 0, "controller", 0);
    route_picks(0, 2);
    route_status(0, "controller", 0, 2, "controller", 0);
    assert(prefs_set("controller_audio", 0) == 0);
    route_status(0, "usb_headset", 0, 2, "controller", 0);
    vau_usb_release();
    close(controller);
    vau_ext_release(VAU_EXT_USB);
    route_picks(0, 0);
    client_drop();
    close(app);
}

static void split_routes(void)
{
    const struct {
        const char *name;
        int choice, owner, sample;
    } routes[] = {{"app", 1, ROUTE_APP, 11}, {"controller", 2, ROUTE_CONTROLLER, 22},
                  {"bluetooth", 3, VAU_EXT_BT, 33}, {"usb_headset", 4, VAU_EXT_USB, 44},
                  {"remote_play", 2, VAU_EXT_REMOTE_PLAY, 55}};
    const vau_ext_owner owners[] = {VAU_EXT_BT, VAU_EXT_USB, VAU_EXT_REMOTE_PLAY};
    const int samples[] = {33, 44, 55};
    for (unsigned out = 0; out < 5; ++out)
        for (unsigned in = 0; in < 5; ++in) {
            // parked: retain old controller pairs for re-enabling USB controller audio.
            if (!cv_usb_audio_enabled() && (out == 1 || out == 4 || in == 1 || in == 4)) continue;
            // Both controller transports cannot own the same physical controller together.
            if ((out == 1 && in == 4) || (out == 4 && in == 1))
                continue;
            int app = accept_pair(0);
            int usb = !cv_usb_audio_enabled() || out == 4 || in == 4 ? -1 : accept_pair(1);
            for (unsigned i = 0; i < 3; ++i)
                (void)vau_ext_acquire(owners[i]);
            route_picks(routes[out].choice, routes[in].choice);
            route_status(routes[out].choice, routes[out].name, 0,
                         routes[in].choice, routes[in].name, 0);
            for (unsigned i = 0; i < 3; ++i) {
                assert(vau_ext_selected_out(owners[i]) == (routes[out].owner == (int)owners[i]));
                assert(vau_ext_selected_in(owners[i]) == (routes[in].owner == (int)owners[i]));
                assert(vau_ext_selected(owners[i]) == (routes[out].owner == (int)owners[i]
                                                      || routes[in].owner == (int)owners[i]));
                int16_t pcm[] = {(int16_t)samples[i], (int16_t)samples[i]};
                vau_ext_mic(owners[i], pcm, 2);
            }
            const int16_t app_pcm[] = {11, 11}, usb_pcm[] = {22, 22};
            assert(send(app, app_pcm, sizeof app_pcm, 0) == sizeof app_pcm);
            if (usb >= 0)
                assert(send(usb, usb_pcm, sizeof usb_pcm, 0) == sizeof usb_pcm);
            read_mic();
            read_ext_mic();
            assert(mic_count == 2 && mic[mic_head] == routes[in].sample
                   && mic[(mic_head + 1) % MIC_CAP] == routes[in].sample);

            // Exercise the real call mixer, not only owner-checked ring entry points.
            int16_t frame[2 * VAU_FRAME];
            for (unsigned i = 0; i < sizeof frame / sizeof frame[0]; ++i)
                frame[i] = 1000;
            peers[0].used = 1;
            vau_fifo_push(&peers[0].fifo, frame);
            vau_fifo_push(&peers[0].fifo, frame);
            play();
            memset(&peers[0], 0, sizeof peers[0]);
            int16_t received[2 * VAU_FRAME];
            if (routes[out].owner == ROUTE_APP || routes[out].owner == ROUTE_CONTROLLER) {
                int fd = routes[out].owner == ROUTE_APP ? app : usb;
                assert(recv(fd, received, sizeof received, MSG_WAITALL) == sizeof received);
                assert(received[2 * VAU_FRAME - 1] > 0 && !ext_out.count);
            } else
                assert(ext_out.count == VAU_FRAME);
            char byte;
            if (routes[out].owner != ROUTE_APP)
                assert(recv(app, &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN);
            if (usb >= 0 && routes[out].owner != ROUTE_CONTROLLER)
                assert(recv(usb, &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN);

            int16_t stereo[2 * DS5_PCM_PREFILL] = {0};
            memset(&ext_out, 0, sizeof ext_out);
            ds5_pcm_receive(&ext_out, (const uint8_t *)stereo, sizeof stereo);
            for (unsigned i = 0; i < 3; ++i)
                if (routes[out].owner != (int)owners[i]) {
                    assert(vau_ext_playback(owners[i], stereo, 1) == 0);
                    assert(ext_out.count == DS5_PCM_PREFILL);
                }
            if (routes[out].owner & 7)
                assert(vau_ext_playback((vau_ext_owner)routes[out].owner, stereo, 1) == 1);
            // A read from the external input ring must not consume it for a socket input.
            if (!(routes[in].owner & 7)) {
                ext_mic_count = 2;
                read_ext_mic();
                assert(ext_mic_count == 2);
                ext_mic_count = 0;
            }
            route_picks(0, 0);
            for (unsigned i = 0; i < 3; ++i)
                vau_ext_release(owners[i]);
            if (usb >= 0) {
                vau_usb_release();
                close(usb);
            }
            client_drop();
            close(app);
        }
}

static void route_fallbacks(void)
{
    for (int choice = 1; choice <= 4; ++choice) {
        route_picks(choice, choice);
        route_status(choice, "app", 1, choice, "app", 1);
    }
    (void)vau_ext_acquire(VAU_EXT_BT);
    route_picks(1, 3); // Explicit app is unavailable, but the BT mic stays explicit.
    route_status(1, "bluetooth", 1, 3, "bluetooth", 0);
    int app = accept_pair(0);
    route_status(1, "app", 0, 3, "bluetooth", 0);
    (void)vau_ext_acquire(VAU_EXT_USB);
    route_picks(3, 4);
    route_status(3, "bluetooth", 0, 4, "usb_headset", 0);
    const int16_t pcm[] = {123, 456};
    int16_t stereo[2 * DS5_PCM_PREFILL] = {0};
    ds5_pcm_receive(&ext_out, (const uint8_t *)stereo, sizeof stereo);
    vau_ext_release(VAU_EXT_USB);
    route_status(3, "bluetooth", 0, 4, "bluetooth", 1);
    assert(ext_out.count == DS5_PCM_PREFILL); // Input fallback never clears output.
    vau_ext_mic(VAU_EXT_USB, pcm, 2);
    assert(!ext_mic_count);
    vau_ext_mic(VAU_EXT_BT, pcm, 2);
    assert(ext_mic_count == 2);
    (void)vau_ext_acquire(VAU_EXT_USB);
    route_status(3, "bluetooth", 0, 4, "usb_headset", 0);
    assert(!ext_mic_count && ext_out.count == DS5_PCM_PREFILL);
    vau_ext_app_mic(VAU_EXT_USB, 1);
    route_status(3, "bluetooth", 0, 4, "app", 1); // Legacy Automatic mic, not BT.
    vau_ext_app_mic(VAU_EXT_USB, 0);
    route_status(3, "bluetooth", 0, 4, "usb_headset", 0);
    // A capture-only USB device supplies the mic without stealing any speaker.
    vau_ext_app_speaker(VAU_EXT_USB, 1);
    route_picks(0, 0);
    route_status(0, "bluetooth", 0, 0, "usb_headset", 0);
    route_picks(4, 4);
    route_status(4, "bluetooth", 1, 4, "usb_headset", 0);
    vau_ext_release(VAU_EXT_BT);
    route_status(4, "app", 1, 4, "usb_headset", 0);
    vau_ext_mic(VAU_EXT_USB, pcm, 2);
    assert(ext_mic_count == 2);
    vau_ext_release(VAU_EXT_USB);
    route_status(4, "app", 1, 4, "app", 1);
    assert(!ext_no_speaker);
    (void)vau_ext_acquire(VAU_EXT_BT);
    vau_ext_app_speaker(VAU_EXT_USB, 0);
    (void)vau_ext_acquire(VAU_EXT_USB);

    route_picks(4, 3);
    vau_ext_mic(VAU_EXT_BT, pcm, 2);
    vau_ext_release(VAU_EXT_USB);
    route_status(4, "bluetooth", 1, 3, "bluetooth", 0);
    assert(ext_mic_count == 2); // Output fallback cannot clear input.
    (void)vau_ext_acquire(VAU_EXT_USB);
    route_status(4, "usb_headset", 0, 3, "bluetooth", 0);
    assert(ext_mic_count == 2);
    route_picks(3, 2);
    route_status(3, "bluetooth", 0, 2, "app", 0);
    (void)vau_ext_acquire(VAU_EXT_REMOTE_PLAY);
    route_status(3, "bluetooth", 0, 2, "app", 0);
    vau_ext_release(VAU_EXT_REMOTE_PLAY);
    route_status(3, "bluetooth", 0, 2, "app", 0);

    route_picks(3, 3);
    // No prefs callback: the next engine tick resolves the saved pick itself.
    assert(prefs_set("speaker", 1) == 0 && output_owner == VAU_EXT_BT);
    tick();
    route_status(1, "app", 0, 3, "bluetooth", 0);
    close(app);
    read_mic();
    route_status(1, "usb_headset", 1, 3, "bluetooth", 0);
    vau_ext_release(VAU_EXT_USB);
    vau_ext_release(VAU_EXT_BT);
    route_picks(0, 0);
}

static void directional_resets(void)
{
    int app = accept_pair(0);
    (void)vau_ext_acquire(VAU_EXT_BT);
    (void)vau_ext_acquire(VAU_EXT_USB);
    route_picks(3, 3);
    const int16_t pcm[] = {123, 456};
    vau_ext_mic(VAU_EXT_BT, pcm, 2);
    mic_push((const uint8_t *)pcm, sizeof pcm);
    pre_count = pending_count = 1;
    vad.hang = 5;
    vad_on = audio_ok = 1;
    start_ticket = ++req_ticket;
    req_push(1);
    uint64_t stale_ticket = start_ticket;
    int16_t stereo[2 * DS5_PCM_PREFILL] = {0};
    ds5_pcm_receive(&ext_out, (const uint8_t *)stereo, sizeof stereo);
    route_picks(4, 3);
    assert(!ext_out.count && ext_mic_count == 2 && mic_count == 2);
    assert(pre_count == 1 && pending_count == 1 && vad.hang == 5 && vad_on && audio_ok);
    ds5_pcm_receive(&ext_out, (const uint8_t *)stereo, sizeof stereo);
    mute = deaf = 1;
    route_picks(4, 1);
    assert(ext_out.count == DS5_PCM_PREFILL && !ext_mic_count && !mic_count);
    assert(!pre_count && !pending_count && !vad.hang && !vad_on && !audio_ok && !start_ticket);
    assert(mute && deaf);
    vau_speaking_sent(stale_ticket);
    assert(!audio_ok); // In-flight confirmation from the old mic cannot reopen audio.
    route_picks(4, 3); // Rapid input changes must retain the queued SPEAKING stop.
    int speaking;
    uint32_t ssrc;
    uint64_t ticket;
    assert(vau_take_speaking(&speaking, &ssrc, &ticket) && speaking == 0);
    assert(!vau_speaking_pending());
    vau_ext_release(VAU_EXT_USB);
    vau_ext_release(VAU_EXT_BT);
    route_picks(0, 0);
    client_drop();
    close(app);
}

static void controller_picks(void)
{
    for (int available = 0; available < 3; ++available) {
        int app = -1;
        if (available) {
            app = accept_pair(0);
            (void)vau_ext_acquire(VAU_EXT_BT);
            (void)vau_ext_acquire(VAU_EXT_USB);
            vau_ext_app_mic(VAU_EXT_USB, available == 2);
        }
        for (int automatic = 0; automatic < 2; ++automatic) {
            assert(prefs_set("controller_audio", automatic) == 0);
            for (int speaker = 0; speaker <= 4; ++speaker)
                for (int microphone = 0; microphone <= 4; ++microphone) {
                    route_picks(speaker, microphone);
                    assert(!vau_controller_wanted());
                }
        }
        if (available) {
            vau_ext_release(VAU_EXT_USB);
            vau_ext_release(VAU_EXT_BT);
            client_drop();
            close(app);
        }
    }
    assert(prefs_set("controller_audio", 0) == 0);
    route_picks(0, 0);
}

static void socket_input_recovery(void)
{
    int app = accept_pair(0), usb = accept_pair(1);
    (void)vau_ext_acquire(VAU_EXT_BT);
    route_picks(3, 2);
    route_status(3, "bluetooth", 0, 2, "controller", 0);
    // Unselected app and selected controller both stop halfway through a sample.
    const uint8_t low = 0x34;
    assert(send(app, &low, 1, 0) == 1 && send(usb, &low, 1, 0) == 1);
    read_mic();
    assert(mic_carry == low && audio_clients.app.mic_phase == 1);
    int16_t stereo[2 * DS5_PCM_PREFILL] = {0};
    ds5_pcm_receive(&ext_out, (const uint8_t *)stereo, sizeof stereo);
    close(usb);
    read_mic();
    route_status(3, "bluetooth", 0, 2, "bluetooth", 1);
    assert(mic_carry == -1 && !mic_count && ext_out.count == DS5_PCM_PREFILL);
    usb = accept_pair(1);
    route_status(3, "bluetooth", 0, 2, "controller", 0);
    const int16_t pcm = 0x1234;
    assert(send(usb, &pcm, sizeof pcm, 0) == sizeof pcm);
    read_mic();
    assert(mic_count == 1 && mic[mic_head] == pcm);
    assert(ext_out.count == DS5_PCM_PREFILL);

    route_picks(2, 1);
    assert(mic_skip == 1 && !mic_count);
    const uint8_t resumed[] = {0x77, 0x56, 0x34}; // stale high byte, then a fresh S16 sample
    assert(send(app, resumed, sizeof resumed, 0) == sizeof resumed);
    read_mic();
    assert(mic_count == 1 && mic[mic_head] == 0x3456 && mic_carry == -1);
    close(app);
    read_mic();
    route_status(2, "controller", 0, 1, "bluetooth", 1);
    app = accept_pair(0);
    route_status(2, "controller", 0, 1, "app", 0);
    route_picks(2, 2);
    assert(send(usb, &pcm, sizeof pcm, 0) == sizeof pcm);
    read_mic();
    assert(mic_count == 1);
    int replacement = accept_pair(0); // Replacing an unselected app must reset neither direction.
    assert(mic_count == 1 && mic[mic_head] == pcm);
    char byte;
    assert(recv(app, &byte, 1, MSG_DONTWAIT) == 0);
    close(app);
    vau_ext_release(VAU_EXT_BT);
    route_picks(0, 0);
    vau_usb_release();
    close(usb);
    client_drop();
    close(replacement);
}

static void split_playback_alignment(void)
{
    for (size_t app_partial = 1; app_partial < 4; ++app_partial)
        for (size_t usb_partial = 1; usb_partial < 4; ++usb_partial) {
            int app = accept_pair(0), usb = accept_pair(1);
            (void)vau_ext_acquire(VAU_EXT_BT);
            route_picks(1, 3);
            int16_t frame[2 * VAU_FRAME];
            memset(frame, 0x5a, sizeof frame);
            out_push(frame);
            partial_fd = audio_clients.app.fd;
            partial_left = app_partial;
            out_flush();
            partial_fd = -1;
            uint8_t received[4 + sizeof frame];
            assert(recv(app, received, app_partial, MSG_WAITALL) == (ssize_t)app_partial);
            route_picks(2, 3);
            memset(frame, 0x6b, sizeof frame);
            out_push(frame);
            partial_fd = audio_clients.controller.fd;
            partial_left = usb_partial;
            out_flush();
            partial_fd = -1;
            assert(recv(usb, received, usb_partial, MSG_WAITALL) == (ssize_t)usb_partial);
            const int16_t pcm[] = {12, 34};
            vau_ext_mic(VAU_EXT_BT, pcm, 2);
            for (int role = 0; role < 2; ++role) {
                size_t partial = role ? usb_partial : app_partial;
                int fd = role ? usb : app;
                route_picks(role + 1, 3);
                assert(out_len == 4 - partial && ext_mic_count == 2);
                memset(frame, 0x37, sizeof frame);
                out_push(frame);
                out_flush();
                size_t remaining = 4 - partial + sizeof frame;
                assert(recv(fd, received, remaining, MSG_WAITALL) == (ssize_t)remaining);
                for (size_t i = 0; i < 4 - partial; ++i)
                    assert(received[i] == 0);
                assert(memcmp(received + 4 - partial, frame, sizeof frame) == 0);
                assert(pcm_clients_socket(&audio_clients, role)->playback_phase == 0);
            }
            route_picks(0, 0);
            vau_ext_release(VAU_EXT_BT);
            vau_usb_release();
            close(usb);
            client_drop();
            close(app);
        }
}

static void refused_usb(void)
{
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    assert(pending_fd == -1);
    pending_fd = fds[0];
    pending_usb = 1;
    char key[CORE_KEY_LEN];
    memset(key, '0', sizeof key);
    assert(send(fds[1], key, sizeof key, 0) == sizeof key);
    check_pending();
    assert(pending_fd == -1 && !vau_usb_connected());
    char ack[2];
    assert(recv(fds[1], ack, sizeof ack, MSG_DONTWAIT) == 0); // No OK/admission.
    close(fds[1]);
}

struct stuck_usb {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    int exit_allowed, started, exited;
};

static void *stuck_usb_thread(void *arg)
{
    struct stuck_usb *usb = arg;
    pthread_mutex_lock(&usb->mutex);
    usb->started = 1;
    pthread_cond_broadcast(&usb->condition);
    while (!usb->exit_allowed)
        pthread_cond_wait(&usb->condition, &usb->mutex);
    usb->exited = 1;
    pthread_cond_broadcast(&usb->condition);
    pthread_mutex_unlock(&usb->mutex);
    return NULL;
}

static void remote_play_reservation(void)
{
    int app = accept_pair(0);
    int usb = accept_pair(1);
    int late[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, late) == 0);
    pending_fd = late[0];
    pending_usb = 1;
    pending_ms = now_ms();
    char key[CORE_KEY_LEN];
    memset(key, '0', sizeof key);
    assert(send(late[1], key, sizeof key / 2, 0) == sizeof key / 2);
    check_pending();
    assert(pending_fd == late[0]); // Authentication began before the reservation.
    assert(vau_remote_play_reserve());
    assert(vau_remote_play_reserved() && vau_usb_blocked());
    assert(!vau_usb_connected() && vau_app_connected());
    assert(!vau_remote_play_reserve()); // Another session cannot steal this lifetime.
    assert(send(late[1], key + sizeof key / 2, sizeof key / 2, 0) == sizeof key / 2);
    check_pending();
    assert(pending_fd == -1 && !vau_usb_connected());
    char ack[2];
    assert(recv(late[1], ack, sizeof ack, MSG_DONTWAIT) == 0);
    close(late[1]);
    refused_usb(); // Late launch after reservation, before any RP route/holding flag.
    struct stuck_usb stuck = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, stuck_usb_thread, &stuck) == 0);
    pthread_mutex_lock(&stuck.mutex);
    while (!stuck.started)
        pthread_cond_wait(&stuck.condition, &stuck.mutex);
    struct timespec deadline;
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_nsec += 10000000; // A short host equivalent of the bounded stop wait.
    if (deadline.tv_nsec >= 1000000000) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000;
    }
    int waited = 0;
    while (!stuck.exited && !waited)
        waited = pthread_cond_timedwait(&stuck.condition, &stuck.mutex, &deadline);
    assert(waited == ETIMEDOUT && !stuck.exited);
    pthread_mutex_unlock(&stuck.mutex);
    vau_remote_play_release(0); // Real blocked owner outlived the stop deadline.
    assert(vau_remote_play_reserved() && vau_usb_blocked());
    refused_usb();
    pthread_mutex_lock(&stuck.mutex);
    stuck.exit_allowed = 1;
    pthread_cond_broadcast(&stuck.condition);
    pthread_mutex_unlock(&stuck.mutex);
    assert(pthread_join(thread, NULL) == 0 && stuck.exited);
    assert(pthread_cond_destroy(&stuck.condition) == 0);
    assert(pthread_mutex_destroy(&stuck.mutex) == 0);
    vau_remote_play_release(1); // Only the eventual join permits worker admission again.
    assert(!vau_remote_play_reserved() && !vau_usb_blocked());
    close(usb);
    usb = accept_pair(1);
    vau_usb_pause(1);
    assert(vau_usb_blocked() && !vau_usb_connected());
    refused_usb(); // Explicit pause also blocks an already-launched worker.
    vau_usb_pause(0);
    close(usb);
    usb = accept_pair(1);
    vau_usb_release();
    close(usb);
    client_drop();
    close(app);
}

static void partial_playback(void)
{
    assert(prefs_set("controller_audio", 1) == 0);
    for (size_t partial = 1; partial < 4; ++partial) {
        int app = accept_pair(0);
        int16_t frame[2 * VAU_FRAME];
        memset(frame, 0x5a, sizeof frame);
        out_push(frame);
        partial_fd = audio_clients.app.fd;
        partial_left = partial;
        out_flush(); // Real socket write, then forced EAGAIN mid-stereo-frame.
        partial_fd = -1;
        uint8_t received[4 + sizeof frame];
        assert(recv(app, received, partial, MSG_WAITALL) == (ssize_t)partial);
        assert(out_len == sizeof frame - partial);
        (void)vau_ext_acquire(VAU_EXT_BT); // Headset handover replaces the parked controller path.
        assert(out_len == 0);
        vau_ext_release(VAU_EXT_BT);
        assert(out_len == 4 - partial);
        memset(frame, 0x37, sizeof frame);
        out_push(frame);
        out_flush();
        size_t remaining = 4 - partial + sizeof frame;
        assert(recv(app, received + partial, remaining, MSG_WAITALL) == (ssize_t)remaining);
        for (size_t i = 0; i < partial; ++i)
            assert(received[i] == 0x5a);
        for (size_t i = partial; i < 4; ++i)
            assert(received[i] == 0);
        assert(memcmp(received + 4, frame, sizeof frame) == 0);
        assert(audio_clients.app.playback_phase == 0);
        client_drop();
        close(app);
    }
    assert(prefs_set("controller_audio", 0) == 0);
}

static int connect_role(int port, int valid)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(fd, (struct sockaddr *)&address, sizeof address) == 0);
    char key[64];
    memset(key, valid ? '0' : 'x',
           sizeof key); // Fixture key: 32 zero bytes, no user key.
    assert(send(fd, key, sizeof key, MSG_NOSIGNAL) == sizeof key);
    return fd;
}

static void wait_flag(int usb, int wanted)
{
    for (int i = 0; i < 200; ++i) {
        if ((usb ? vau_usb_connected() : vau_app_connected()) == wanted)
            return;
        usleep(10000);
    }
    assert(!"engine ownership flag timed out");
}

static void closed(int fd)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    assert(poll(&p, 1, 2000) > 0);
    char byte;
    assert(recv(fd, &byte, 1, 0) == 0);
    close(fd);
}

static void alive(int fd)
{
    char byte;
    assert(recv(fd, &byte, 1, MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
}

static void relay_transports(void)
{
    attached = 0; external_select();
    attached = 1; mute = deaf = 0;
    route_picks(1, 1);
    int app = accept_pair(0);
    assert(output_fd == audio_clients.app.fd && input_fd == audio_clients.app.fd);
    int16_t pcm[2 * VAU_FRAME];
    for (unsigned i = 0; i < 2 * VAU_FRAME; ++i) pcm[i] = (int16_t)i;
    out_push(pcm);
    assert(out_len == sizeof pcm);
    int relay = accept_pair(2);
    assert(output_fd == relay_client.fd && input_fd == audio_clients.app.fd && !out_len);
    uint8_t wire[4096];
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[0] == 'C' && wire[1] == 1);
    partial_fd = relay_client.fd; partial_left = 3;
    out_push(pcm); out_flush(); // Split the P header, retaining its payload and alignment.
    assert(relay_tx_len == 1 + sizeof pcm);
    partial_left = 4096; relay_flush(); partial_fd = -1;
    assert(!relay_tx_len);
    assert(recv(relay, wire, 4 + sizeof pcm, MSG_WAITALL) == 4 + sizeof pcm);
    assert(wire[0] == 'P' && !memcmp(wire + 4, pcm, sizeof pcm));
    assert(recv(app, wire, sizeof wire, MSG_DONTWAIT) < 0 && errno == EAGAIN);
    // On output switch finish a started frame, discard the next old playback,
    // then send control without corrupting the stream.
    partial_fd = relay_client.fd; partial_left = 3;
    out_push(pcm); out_flush();
    out_push(pcm); out_flush();
    assert(relay_tx_len == 5 + 2 * sizeof pcm);
    (void)vau_ext_acquire(VAU_EXT_BT); route_picks(3, 1);
    assert(output_owner == VAU_EXT_BT && relay_tx_len == 1 + sizeof pcm);
    partial_left = 8192; relay_controls(); relay_flush(); partial_fd = -1;
    assert(recv(relay, wire, 8 + sizeof pcm, MSG_WAITALL) == 8 + sizeof pcm);
    assert(wire[0] == 'P' && wire[4 + sizeof pcm] == 'C' && !relay_tx_len);
    route_picks(1, 1); vau_ext_release(VAU_EXT_BT);
    // Socket survives game suspension; fresh app bytes, not connection, own capture.
    int16_t speech = 123;
    assert(send(app, &speech, sizeof speech, 0) == sizeof speech);
    read_mic(); external_select();
    assert(input_fd == audio_clients.app.fd && app_mic_ms);
    mic_wanted_ms = now_ms() - 1001;
    app_mic_ms = now_ms() - 501;
    external_select();
    assert(audio_clients.app.fd >= 0 && input_fd == relay_client.fd);
    relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[1] == 3);
    assert(send(app, &speech, sizeof speech, 0) == sizeof speech);
    read_mic(); external_select(); // Discarded app bytes also prove it resumed.
    assert(input_fd == audio_clients.app.fd);
    relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[1] == 1);
    vau_set_flags(1, 0); external_select();
    app_mic_ms = 0;
    vau_set_flags(0, 0); external_select();
    assert(mic_wanted && input_fd == audio_clients.app.fd);
    mic_wanted_ms = now_ms() - 900; external_select();
    assert(input_fd == audio_clients.app.fd);
    mic_wanted_ms = now_ms() - 1001; external_select();
    assert(input_fd == relay_client.fd);
    relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[1] == 3);
    // No bytes yet on reconnection either; renew the unmute grace for this path.
    vau_set_flags(1, 0); vau_set_flags(0, 0); external_select();
    relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[1] == 1);
    close(app); read_mic(); // Disconnection also falls back to relay.
    assert(input_fd == relay_client.fd);
    relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[0] == 'C' && wire[1] == 3);
    app = accept_pair(0); // App returns: it owns capture again, relay mic closes.
    assert(input_fd == audio_clients.app.fd && output_fd == relay_client.fd);
    relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[0] == 'C' && wire[1] == 1);
    close(app); read_mic();
    relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[1] == 3);
    // Fragmented mic frame, unknown frame, then status: no raw PCM alignment.
    const uint8_t mic_wire[] = {'?',0,1,0,99,'M',0,4,0,1,0,2,0};
    assert(send(relay, mic_wire, 7, 0) == 7); relay_read(); assert(!mic_count);
    assert(send(relay, mic_wire + 7, sizeof mic_wire - 7, 0) == sizeof mic_wire - 7);
    relay_read(); assert(mic_count == 2);
    app = accept_pair(0);
    const uint8_t status[] = {'S',5,0,0};
    assert(send(relay, status, sizeof status, 0) == sizeof status);
    relay_read(); external_select();
    assert(output_fd == relay_client.fd && input_fd == audio_clients.app.fd && !mic_count);
    attached = 1; mute = deaf = 0;
    relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[0] == 'C' && wire[1] == 1);
    // Healthy relay still cannot take the app mic; drop the app before testing relay capture.
    const uint8_t healthy[] = {'S',3,0,0};
    assert(send(relay, healthy, 4, 0) == 4); relay_read(); external_select();
    assert(input_fd == audio_clients.app.fd);
    close(app); read_mic();
    assert(input_fd == relay_client.fd);
    relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[1] == 3);
    deaf = 1; relay_controls(); relay_flush(); // deafened, unmuted: no capture, no playback
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[0] == 'C' && wire[1] == 0);
    deaf = 0; relay_controls(); relay_flush();
    assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[1] == 3);
    // Call output / Call input devices (audio_route.h): the output port changes, the relay keeps
    // capturing the controller mic every time, and the pad is never taken over.
    {
        static const struct { int out, flags; } devices[] = {
            {AUDIO_OUT_CONTROLLER, 3 | AUDIO_RELAY_PERSONAL},
            {AUDIO_OUT_PAD_SPEAKER, 3 | AUDIO_RELAY_PERSONAL | AUDIO_RELAY_PADSPK},
            {AUDIO_OUT_TV, 3}, // TV speakers + controller mic
        };
        assert(prefs_set("audio_in_device", AUDIO_IN_CONTROLLER) == 0);
        for (unsigned i = 0; i < sizeof devices / sizeof *devices; i++) {
            assert(prefs_set("audio_out_device", devices[i].out) == 0);
            external_select();
            assert(output_owner == ROUTE_APP && output_fd == relay_client.fd);
            assert(input_owner == ROUTE_APP && input_fd == relay_client.fd);
            relay_controls(); relay_flush();
            assert(recv(relay, wire, 4, MSG_WAITALL) == 4 && wire[0] == 'C' && wire[1] == devices[i].flags);
        }
        assert(prefs_get("speaker") == 1 && prefs_get("microphone") == 1 && prefs_get("discord_audio_target") == 0);
    }
    route_picks(1, 3); // BT unavailable: falls back to Automatic, still relay.
    (void)vau_ext_acquire(VAU_EXT_BT); external_select();
    assert(input_owner == VAU_EXT_BT);
    const uint8_t stale[] = {'M',0,4,0,9,0,9,0};
    assert(send(relay, stale, 5, 0) == 5);
    route_picks(1, 1);
    assert(input_fd == relay_client.fd && mic_count == 0);
    assert(send(relay, stale + 5, 3, 0) == 3); relay_read(); assert(mic_count == 0);
    vau_ext_release(VAU_EXT_BT);
    assert(send(relay, status, sizeof status, 0) == sizeof status); relay_read(); external_select();
    assert(input_fd == -1); // No app, relay mic unavailable: no capture transport.
    attached = 0; mute = 1;
    int extra = accept_pair(2); // Second authenticated relay gets no ACK.
    assert(recv(extra, wire, sizeof wire, MSG_DONTWAIT) == 0); close(extra);
    app = accept_pair(0);
    // Automatic's last fallback also selects relay output, app input when connected.
    route_picks(0, 0);
    assert(output_fd == relay_client.fd && input_fd == audio_clients.app.fd);
    close(relay); relay_read();
    assert(relay_client.fd == -1 && output_fd == audio_clients.app.fd && input_fd == audio_clients.app.fd);
    out_push(pcm); out_flush();
    assert(recv(app, wire, sizeof pcm, MSG_WAITALL) == sizeof pcm && !memcmp(wire, pcm, sizeof pcm));
    close(app); read_mic();
}

static void relay_picks(void)
{
    assert(prefs_set("overlay", 0) == 0);
    route_picks(3, 4);
    reload_result = 0; test_overlay_state = "reloading";
    assert(vau_relay_pick(1) == 0 && reload_calls == 1 && prefs_get("overlay") == 1);
    assert(vau_relay_pick(0) == -1 && reload_calls == 1);
    vau_relay_status status; vau_relay_snapshot(&status);
    assert(status.seq == 1 && status.input && !strcmp(status.result, "pending"));
    int relay = accept_pair(2);
    vau_relay_snapshot(&status);
    assert(status.connected && !strcmp(status.result, "ok") && prefs_get("microphone") == 1);
    assert(prefs_get("speaker") == 3);
    close(relay); relay_read();
    assert(prefs_set("overlay", 0) == 0);
    assert(vau_relay_pick(0) == 0);
    relay_pick.deadline = now_ms() - 1; relay_tick();
    vau_relay_snapshot(&status);
    assert(status.seq == 2 && !strcmp(status.result, "failed"));
    assert(prefs_get("overlay") == 0 && prefs_get("speaker") == 3 && prefs_get("microphone") == 1);
    reload_result = -1;
    assert(vau_relay_pick(0) == 0 && !strcmp(relay_pick.result, "failed") && prefs_get("overlay") == 0);
    reload_result = 0;
    assert(vau_relay_pick(0) == 0);
    test_overlay_state = "stopped"; relay_tick(); // a slow start is not a failure
    assert(!strcmp(relay_pick.result, "pending") && prefs_get("overlay") == 1);
    relay_pick.deadline = now_ms() - 1; relay_tick();
    assert(!strcmp(relay_pick.result, "failed") && prefs_get("overlay") == 0);
    route_picks(0, 0);
}

static int system_set_result, system_set_calls, system_set_muted;
static int engine_system_mute_set(int muted)
{
    // The platform call must run without the audio or voice mutex held.
    assert(pthread_mutex_trylock(&mu) == 0);
    pthread_mutex_unlock(&mu);
    (void)voice_request_pending();
    system_set_calls++;
    system_set_muted = muted;
    return system_set_result;
}

// Exercise the real engine and voice state together, without a PS5 SDK or thread.
static void universal_mute(void)
{
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    relay_client.fd = fds[0];
    relay_control = -1;
    input_owner = output_owner = ROUTE_APP;
    input_fd = output_fd = relay_client.fd;
    attached = 1;
    voice_join(NULL, "umm-test");
    voice_op4 request;
    assert(voice_set_flags(0, 0) == 0);
    assert(voice_take_request(&request) && !request.mute && !request.system_mute);
    assert(mic_wanted);

    for (int user_mute = 0; user_mute <= 1; user_mute++) {
        assert(voice_set_flags(user_mute, 0) == 0);
        assert(voice_take_request(&request));
        mic_count = 1;
        system_mute_update(1);
        assert(!mic_count);
        assert(system_mute && !mic_wanted && mute == user_mute);
        assert(voice_take_request(&request) && request.system_mute);
        assert(request.mute == user_mute && (request.mute || request.system_mute));
        char *text = voice_state_json();
        cJSON *state = cJSON_Parse(text);
        free(text);
        assert(state && cJSON_IsTrue(cJSON_GetObjectItem(state, "system_mute")));
        assert(cJSON_IsTrue(cJSON_GetObjectItem(state, "mute")) == user_mute);
        cJSON_Delete(state);
        relay_controls(); relay_flush();
        uint8_t wire[4];
        assert(recv(fds[1], wire, sizeof wire, MSG_WAITALL) == 4);
        assert(wire[0] == 'C' && wire[1] == 1); // Speaker stays on, mic off.
        system_mute_update(1);
        assert(!voice_request_pending()); // No repeated voice update for an unchanged UMM.

        system_mute_update(0);
        assert(!system_mute && mic_wanted == !user_mute && mute == user_mute);
        assert(voice_take_request(&request) && !request.system_mute);
        assert((request.mute || request.system_mute) == user_mute);
        relay_controls(); relay_flush();
        if (!user_mute) {
            assert(recv(fds[1], wire, sizeof wire, MSG_WAITALL) == 4);
            assert(wire[0] == 'C' && wire[1] == 3);
        } else {
            assert(recv(fds[1], wire, sizeof wire, MSG_DONTWAIT) == -1);
            assert(errno == EAGAIN || errno == EWOULDBLOCK);
        }
    }

    system_mute_set_hook = engine_system_mute_set;
    for (int fail = 0; fail <= 1; fail++) {
        system_set_result = fail ? -1 : 0;
        for (int requested = 1; requested >= 0; requested--) {
            int calls = system_set_calls;
            assert(voice_set_flags(requested, -1) == 0);
            // Already at the target (a failed mute left the console unmuted): no switch call.
            assert(system_set_calls == calls + !(fail && !requested));
            assert(system_set_calls == calls || system_set_muted == requested);
            assert(voice_take_request(&request));
            assert(request.mute == (fail ? requested : 0));
            assert(request.system_mute == (fail ? 0 : requested));
            assert((request.mute || request.system_mute) == requested);
            assert(mute == request.mute && system_mute == request.system_mute);
            assert(mic_wanted == !requested);
        }
    }
    // A failed system set leaves a user mute; successful unmute must clear it.
    assert(voice_set_flags(1, -1) == 0);
    assert(voice_take_request(&request) && request.mute && !request.system_mute);
    system_set_result = 0;
    assert(voice_set_flags(0, -1) == 0);
    assert(voice_take_request(&request) && !request.mute && !request.system_mute);
    assert(!mute && !system_mute && mic_wanted);
    assert(voice_set_flags(1, -1) == 0);
    assert(voice_take_request(&request) && !request.mute && request.system_mute);
    system_mute_update(0); // Controller unmute fully unmutes after a successful app mute.
    assert(voice_take_request(&request) && !request.mute && !request.system_mute);
    assert(!mute && !system_mute && mic_wanted);
    // Deafen-only requests leave system mute alone.
    int calls = system_set_calls;
    assert(voice_set_flags(-1, 1) == 0);
    assert(system_set_calls == calls && !mic_wanted);
    assert(voice_take_request(&request) && request.deaf);
    assert(voice_set_flags(-1, 0) == 0 && mic_wanted);
    assert(voice_take_request(&request) && !request.deaf);
    // Mute twice: the second request finds the console muted and does not switch it again.
    calls = system_set_calls;
    assert(voice_set_flags(1, -1) == 0 && system_set_calls == calls + 1);
    voice_take_request(&request);
    assert(voice_set_flags(1, -1) == 0 && system_set_calls == calls + 1 && system_mute && !mute);
    voice_take_request(&request);
    // Leaving a call while muted gives the console its mic back.
    voice_leave();
    assert(system_set_calls == calls + 2 && system_set_muted == 0 && !system_mute);
    voice_take_request(&request);
    // No call: leaving never touches a console mute that is not ours.
    system_mute_update(1);
    calls = system_set_calls;
    voice_leave();
    assert(system_set_calls == calls && system_mute);
    system_mute_update(0);
    voice_take_request(&request);
    // A new call starts muted on the console's mute (the controller light shows it).
    voice_join(NULL, "umm-test");
    assert(system_set_calls == calls + 1 && system_set_muted == 1 && system_mute && !mute && !mic_wanted);
    assert(voice_take_request(&request) && !request.mute && request.system_mute);
    voice_leave(); // and ending it unmutes the console
    assert(system_set_calls == calls + 2 && system_set_muted == 0 && !system_mute);
    voice_take_request(&request);
    // The switch "works" but the console reads back unmuted: the start mute stays Discord-only.
    system_mute_readback = 0;
    voice_join(NULL, "umm-test");
    assert(system_set_calls == calls + 3 && mute && !system_mute && !mic_wanted);
    assert(voice_take_request(&request) && request.mute && !request.system_mute);
    system_mute_readback = -1;
    voice_leave();
    voice_take_request(&request);
    // A failed unmute at the end of a call stays due and is retried by the tick.
    voice_join(NULL, "umm-test");
    voice_take_request(&request);
    assert(system_mute);
    system_set_result = -1;
    voice_leave();
    assert(system_mute);
    system_set_result = 0;
    voice_tick();
    assert(!system_mute);
    calls = system_set_calls;
    voice_tick(); // released: nothing more to do
    assert(system_set_calls == calls);
    voice_take_request(&request);
    system_mute_set_hook = NULL;
    voice_leave();
    voice_take_request(&request);
    attached = 0;
    relay_drop();
    close(fds[1]);
    input_fd = output_fd = -1;
}

static void parked_controller_routes(void)
{
    refused_usb();
    assert(prefs_set("controller_audio", 1) == 0);
    int app = accept_pair(0);
    route_picks(0, 0);
    route_status(0, "app", 0, 0, "app", 0);
    assert(!vau_controller_wanted());
    assert(!vau_ext_acquire(VAU_EXT_REMOTE_PLAY));
    assert(!(ext_available & VAU_EXT_REMOTE_PLAY));
    (void)vau_ext_acquire(VAU_EXT_BT);
    route_picks(2, 2);
    route_status(1, "app", 0, 1, "app", 0); // Legacy choice 2 exactly matches choice 1.
    assert(!vau_controller_wanted());
    route_picks(0, 0);
    route_status(0, "bluetooth", 0, 0, "bluetooth", 0); // Saved opt-in cannot steal Automatic.
    vau_ext_release(VAU_EXT_BT);
    client_drop(); close(app);
    assert(prefs_set("controller_audio", 0) == 0);
}

static void relay_call_notices(void)
{
    const int64_t start = now_ms();
    output_owner = input_owner = ROUTE_APP;
    relay_notice_tick(0, start);
    test_overlay_state = "running";
    int before = call_audio_notices;
    relay_notice_tick(1, start);
    relay_notice_tick(1, start + 89999);
    assert(call_audio_notices == before);
    relay_notice_tick(1, start + 90000);
    relay_notice_tick(1, start + 100000);
    assert(call_audio_notices == before + 1); // Deadline fires once despite repeated ticks.
    test_overlay_state = "off";
    relay_notice_tick(2, start + 100002); // Direct call switch, no idle engine tick between calls.
    relay_notice_tick(2, start + 200000);
    assert(call_audio_notices == before + 2); // Next call can warn again.
    for (const char **state = (const char *[]){"failed", "error", "off", NULL}; *state; ++state) {
        relay_notice_tick(0, start);
        test_overlay_state = *state;
        output_owner = input_owner = VAU_EXT_BT;
        relay_notice_tick(1, start);
        assert(call_audio_notices == before + 2);
        input_owner = ROUTE_APP; // Either direction using TV / Controller is enough.
        relay_notice_tick(1, start + 1);
        relay_notice_tick(1, start + 2);
        assert(call_audio_notices == before + 3);
        ++before;
    }
    relay_notice_tick(0, start);
    test_overlay_state = "running";
    relay_client.fd = 123; // Connected once: the "never connected" deadline no longer applies.
    relay_notice_tick(1, start);
    relay_client.fd = -1;
    relay_notice_tick(1, start + 90000);
    assert(call_audio_notices == before + 2);
    relay_notice_tick(0, start);
    test_overlay_state = "reloading";
    output_owner = input_owner = ROUTE_APP;
}

int main(void)
{
    char directory[] = "/tmp/ps5-discord-pcm-test-XXXXXX";
    assert(mkdtemp(directory));
    const unsigned char raw[32] = {0};
    assert(core_key_make(directory, raw) == 0);
    prefs_load(directory, 1);
    universal_mute();
    speech_onsets();
    speaking_wakeup();
    automatic_routes();
    // parked: old USB transport lifetime checks apply only when cv_usb_audio_enabled() returns 1.
    if (cv_usb_audio_enabled()) {
        external_routes();
        retained_controller_routes();
        remote_play_reservation();
        socket_input_recovery();
        split_playback_alignment();
    }
    parked_controller_routes();
    relay_call_notices();
    partial_playback();
    split_routes();
    route_fallbacks();
    directional_resets();
    controller_picks();
    relay_transports();
    relay_picks();
    vau_init();
    int bad = connect_role(VAU_USB_PORT, 0);
    closed(bad);
    assert(!vau_usb_connected());
    int app = connect_role(VAU_PORT, 1);
    wait_flag(0, 1);
    int usb = connect_role(VAU_USB_PORT, 1);
    closed(usb); // Parked bridge never receives an OK or owns the USB interface.
    wait_flag(1, 0);
    alive(app);
    int replacement = connect_role(VAU_PORT, 1);
    closed(app);
    alive(replacement);
    wait_flag(0, 1);
    alive(replacement); // App remains available after rejected USB bridge admission.
    close(replacement);
    wait_flag(0, 0);
    char path[256];
    snprintf(path, sizeof path, "%s/control.key", directory);
    assert(unlink(path) == 0);
    snprintf(path, sizeof path, "%s/prefs-00000001", directory);
    assert(unlink(path) == 0 && rmdir(directory) == 0);
    puts("PCM engine: wrong key and parked USB rejected, app replacement, external owners, "
         "partial stereo alignment, speech buffering/pre-roll, RTP continuity, "
         "disconnect/timeout/mute discard, SPEAKING wake/drain, Automatic and split routes, "
         "directional fallback/reset, legacy choice alias, ignored controller opt-in, "
         "once-per-call overlay warning, relay handover/framing/mic fallback/stale drain, pending pick success/timeout/refusal/failure passed");
    return 0;
}
