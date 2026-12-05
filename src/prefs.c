// SPDX-License-Identifier: AGPL-3.0-or-later
#include "prefs.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>

#include "audio_route.h"
#include "log.h"
#include "video_policy.h"

typedef struct {
    const char *key;
    int min, max, def;
    int value;
} pref;

static pref prefs[] = {
    {"golive_quality", 0, 3, 0, 0}, // broadcast.h bc_profile: 720p30, 720p60, 1080p30, 1080p60
    {"golive_method", 0, 1, 0, 0}, // parked: effective_value forces 0; restore it and broadcast.c to enable Remote Play
    {"golive_bitrate", 0, 19, 0, 0}, // broadcast.c bitrate_for: 0 recommended, n: n + 1 Mbit/s (wireless)
    {"golive_keep_pad", 0, 1, 1, 0}, // broadcast.c: Go Live leaves the USB controller on the console (no pad takeover)
    {"golive_codec", 0, 2, 0, 0},    // Go Live video codec: 0 AVC/H.264 (Discord-decodable), 1 AVC forced, 2 HEVC (HDR, NOT Discord-decodable)
    {"golive_hdr", 0, 1, 0, 0},      // request HDR dynamic range: 0 SDR tone-mapped (console HDR may stay on), 1 HDR (HEVC only)
    {"mic_gain", 0, 10, 5, 5},      // 5 = as captured, 10 = twice
    {"mic_sensitivity", 0, 10, 5, 5}, // 5 = RMS 150, 2 dB more sensitive per step
    {"mic_agc", 0, 1, 1, 1},        // automatic mic level (mic_agc.h)
    {"mute_tv", 0, 1, 1, 1},        // TV silent while a Bluetooth or USB-audio headset has the game sound (game_audio.cpp)
    {"call_volume", 0, 10, 5, 5},   // the voices heard: 5 = as received, 10 = twice
    {"discord_volume", 0, 100, 100, 100}, // Discord only (the call mix, voice_audio.c play), in %: never a boost; overlay steps by 5
    {"headset_volume", 0, 10, 10, 10}, // 0 = mute; 1..10 = (step - 10) * 4 dB, never boost
    {"call_game_audio", 0, 2, 1, 1}, // Bluetooth in calls: off, duck, full
    {"discord_audio_target", 0, 1, 0, 0}, // call audio port: 0 MAIN (console output), 1 PERSONAL (controller speaker/jack); relay_worker.inc
    {"controller_audio", 0, 1, 0, 0}, // opt-in automatic USB mic/speaker capture during calls
    {"speaker", 0, 4, 0, 0},       // Automatic, console/app, USB controller, Bluetooth, USB audio
    {"microphone", 0, 4, 0, 0},
    {"usb_headset", 0, 3, 0, 0},   // Automatic, Always, Manual, Off; Always/Manual lease during calls
    {"usb_headset_vid", 0, 65535, 0, 0},
    {"usb_headset_pid", 0, 65535, 0, 0},
    {"usb_out_vid", 0, 65535, 0, 0},
    {"usb_out_pid", 0, 65535, 0, 0},
    {"usb_in_vid", 0, 65535, 0, 0},
    {"usb_in_pid", 0, 65535, 0, 0},
    // Per-device call audio (audio_route.h): the primary control. -1 = not chosen yet, derived from
    // speaker/discord_audio_target (output) or microphone (input); writes keep those in step.
    {"audio_out_device", -1, AUDIO_OUT_COUNT - 1, -1, -1},
    {"audio_in_device", -1, AUDIO_IN_COUNT - 1, -1, -1},
    {"notify_dm", 0, 1, 1, 1},      // DMs and mentions (chat.c notify_kind)
    {"notify_server", 0, 2, 1, 1},  // server messages: 0 off, 1 as set in Discord, 2 every one
    {"notify_system", 0, 1, 1, 1},  // PS5 alerts while the app is not on screen
    {"notify_live", 0, 1, 0, 0},    // ... and while Go Live is on (they would be on the stream)
    {"quiet_hours", 0, 4, 0, 0},    // notify.c: no sounds, no PS5 alerts
    {"share_game", 0, 1, 1, 1},     // Discord shows the game in front on this console, or "PS5" for this app (presence.h)
    {"bt_handsfree", 0, 1, 0, 0},   // Bluetooth headset: hands-free for calls even on AirPods (src/bt)
    {"overlay_glance", 0, 2, 1, 1}, // in-game overlay's glance card: 0 off, 1 while someone talks, 2 always
    {"overlay_pill_corner", 0, 3, 1, 1}, // 0 top left, 1 top right, 2 bottom left, 3 bottom right
    {"overlay_card_corner", 0, 3, 1, 1}, // independent talking-card corner; same order
    {"overlay", 0, 1, 1, 1},        // in-game overlay (overlay/, loaded into the system UI): enabled by default
    {"overlay_pos", 0, 5, 0, 0},    // legacy position, retained for older overlays
    {"overlay_open", 0, 1, 0, 0}, // 0 hold Options, 1 custom buttons
    {"overlay_combo", 0, 1048575, 0, 0}, // ShellUI GamePadButtons mask
    {"overlay_hold", 0, 12, 3, 3},  // opening gesture: 0.3 s + this many tenths
    {"overlay_mute_chord", 0, 3, 1, 1}, // panel closed, held 0.4 s toggles mute: 0 off, 1 Options + Square, 2 L3 + R3, 3 L1 + R1 + Square
    {"overlay_autoload", 0, 1, 0, 0}, // the core starts and the overlay is not loaded: reload the home screen
    // video receive: 1 = negotiate H.264 video, 0 = audio-only. Default OFF until a decoder exists:
    // it is enabled (default 1) when the in-app video player ships. Overlay LIVE/CAM badges do not need it.
    {"video_receive", 0, 1, 0, 0},
    // Debug only (video_dump.h): with video_receive on, write the first decrypted camera frames
    // of the call to /data/dcord/video-dump for ffprobe on a PC. 0 off, 1 = 30 frames, 2..600 frames,
    // except 3 = the first 30 DECODED frames instead (needs video_decode): <stem>.y4m + luma .pgm.
    {"video_dump", 0, 600, 0, 0},
    // Phase 2a (video_decode.h): with video_receive on, H.264-decode received video in the core
    // (at most 2 users) into NV12 frame rings. 0 off (default), 1..4 = on with that many decode threads.
    {"video_decode", 0, 4, 0, 0},
    // The one video switch (video_policy.h): 0 Off (no negotiation, no decode, no frames to the
    // app), 1 Thumbnails only (default), 2 Full. video_receive and video_decode above are read
    // DERIVED from it (effective_value); video_decode's stored 1..4 only picks the thread count.
    {"video_mode", 0, 2, VMODE_DEFAULT, VMODE_DEFAULT},
    // Hardware decode in the app (src/video_au.h, docs/HWDECODE-LIVE.md). 0 off: the core decodes in
    // software only. 1 (default since feature/hwdecode-live): the core ALSO forwards the decrypted units
    // of the one user the app subscribes to (GET /api/video_au) and the app decodes them in hardware
    // when its startup probe is sound; the core's software decode keeps running, so the app falls
    // back to it at once. 2: as 1, and the core skips its own software decode of that user while
    // the app subscribes (saves CPU, no instant fallback: opt-in until measured).
    {"video_hwdec", 0, 2, 1, 1},
    // 1 once video_hwdec was set on purpose (Settings, or any client). Files written before the
    // default became 1 hold "video_hwdec 0" that nobody chose: without this flag it is read as the
    // default instead (prefs_load).
    {"video_hwdec_chosen", 0, 1, 0, 0},
    // Debug only, with video_hwdec on: the core serves a synthetic stream as user "1" (VFWD_SYNTH_USER)
    // from /data/dcord/hwdec-synth.h264, looped at 30 fps, so the path can be measured without a call.
    {"video_hwdec_synth", 0, 1, 0, 0},
    // The app's video textures (app/src/gfx/yuv_video.hpp, deliverables-34). 0 (default): the app converts
    // each NV12 picture to RGBA on the CPU and uploads 4 bytes a pixel, as before. 1: it uploads the NV12
    // planes (R8 + RG8, 1.5 bytes a pixel) and a fragment shader converts them, when the GL probe passed.
    // The core only stores it.
    {"video_yuv_shader", 0, 1, 0, 0},
};
#define COUNT ((int)(sizeof prefs / sizeof *prefs))

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char file[220];

static pref *find(const char *key)
{
    for (int i = 0; i < COUNT; i++)
        if (strcmp(prefs[i].key, key) == 0)
            return &prefs[i];
    return NULL;
}

static atomic_int loaded; // a console user's settings are in (prefs_load ran once)

int prefs_loaded(void)
{
    return loaded;
}

void prefs_load(const char *data_dir, int32_t user)
{
    pthread_mutex_lock(&lock);
    snprintf(file, sizeof file, "%s/prefs-%08x", data_dir, (unsigned)user);
    for (int i = 0; i < COUNT; i++)
        prefs[i].value = prefs[i].def;
    FILE *f = fopen(file, "r");
    if (!f) { // the one file of before per-user settings goes to the first user who runs
        char legacy[220];
        snprintf(legacy, sizeof legacy, "%s/prefs", data_dir);
        if (rename(legacy, file) == 0)
            f = fopen(file, "r");
    }
    if (!f) {
        loaded = 1;
        pthread_mutex_unlock(&lock);
        return;
    }
    char key[64];
    int v;
    while (fscanf(f, "%63s %d", key, &v) == 2) {
        pref *p = find(key);
        if (p && v >= p->min && v <= p->max)
            p->value = v;
    }
    fclose(f);
    pref *hw = find("video_hwdec"), *hw_chosen = find("video_hwdec_chosen");
    if (hw && hw_chosen && !hw_chosen->value)
        hw->value = hw->def; // a value saved before the default changed, not a choice
    loaded = 1;
    pthread_mutex_unlock(&lock);
}

// parked: remove these read overrides to restore legacy methods, opt-in and choice 2.
// Keep saved integers and accepted ranges for compatibility with older clients.
static int effective_value(const pref *p)
{
    if (!strcmp(p->key, "golive_method") || !strcmp(p->key, "controller_audio")) return 0;
    if ((!strcmp(p->key, "speaker") || !strcmp(p->key, "microphone")) && p->value == 2) return 1;
    if (!strcmp(p->key, "audio_out_device") && p->value == AUDIO_OUT_LEGACY)
        return audio_out_from_legacy(find("speaker")->value, find("discord_audio_target")->value);
    if (!strcmp(p->key, "audio_in_device") && p->value == AUDIO_IN_LEGACY)
        return audio_in_from_legacy(find("microphone")->value);
    // The old video switches follow video_mode (lock held: find is safe here).
    if (!strcmp(p->key, "video_receive") || !strcmp(p->key, "video_decode")) {
        const pref *mode = find("video_mode"), *threads = find("video_decode");
        const vmode_flags f = vmode_derive(mode ? mode->value : VMODE_DEFAULT, threads ? threads->value : 0);
        return p->key[6] == 'r' ? f.receive : f.decode_threads;
    }
    return p->value;
}

// lock held. The device prefs and the older route keys describe one choice: keep them in step.
// A device write sets the older keys (older overlays, bc_diag, the web page read them); an older
// key written by an older client keeps the device only when it still maps to the same keys
// (Controller speaker survives speaker 1 + target 1), else the device follows the older keys.
static void audio_keys_sync(const pref *p)
{
    pref *out = find("audio_out_device"), *in = find("audio_in_device");
    pref *speaker = find("speaker"), *target = find("discord_audio_target"), *mic = find("microphone");
    if (p == out && out->value >= 0) {
        int s, t;
        audio_out_to_legacy(out->value, &s, &t);
        speaker->value = s;
        if (t >= 0) target->value = t;
    } else if (p == in && in->value >= 0) {
        mic->value = audio_in_to_legacy(in->value);
    } else if ((p == speaker || p == target) && out->value >= 0) {
        int s, t;
        audio_out_to_legacy(out->value, &s, &t);
        const int now = speaker->value == ROUTE_PICK_USB_CONTROLLER ? ROUTE_PICK_APP : speaker->value;
        if (s != now || (t >= 0 && t != target->value)) out->value = AUDIO_OUT_LEGACY;
    } else if (p == mic && in->value >= 0) {
        const int now = mic->value == ROUTE_PICK_USB_CONTROLLER ? ROUTE_PICK_APP : mic->value;
        if (audio_in_to_legacy(in->value) != now) in->value = AUDIO_IN_LEGACY;
    }
}

int prefs_get(const char *key)
{
    pthread_mutex_lock(&lock);
    pref *p = find(key);
    int value = p ? effective_value(p) : 0;
    pthread_mutex_unlock(&lock);
    return value;
}

int prefs_set(const char *key, int value)
{
    pref *p = find(key);
    if (!p || value < p->min || value > p->max)
        return -1;
    pthread_mutex_lock(&lock);
    // An older app writing the old video keys moves video_mode with them (0 = Off, a nonzero
    // value while Off = the default mode); video_decode keeps its value as the thread count.
    if (!strcmp(key, "video_receive") || !strcmp(key, "video_decode")) {
        pref *mode = find("video_mode");
        const int was = mode->value;
        mode->value = vmode_after_legacy_set(mode->value, value);
        if (mode->value != was)
            LOG("prefs: %s %d moves video_mode %s -> %s", key, value, vmode_name(was), vmode_name(mode->value));
        if (key[6] == 'r')
            value = p->value; // receive is derived: nothing of its own to store
    }
    if (!strcmp(key, "video_mode") && p->value != value)
        LOG("prefs: video_mode %s -> %s", vmode_name(p->value), vmode_name(value));
    p->value = value;
    if (!strcmp(key, "video_hwdec"))
        find("video_hwdec_chosen")->value = 1;
    audio_keys_sync(p);
    char tmp[240];
    snprintf(tmp, sizeof tmp, "%s.tmp", file);
    FILE *f = fopen(tmp, "w");
    int ok = f != NULL;
    for (int i = 0; ok && i < COUNT; i++)
        ok = fprintf(f, "%s %d\n", prefs[i].key, prefs[i].value) > 0;
    if (f && fclose(f) != 0)
        ok = 0;
    if (!ok || rename(tmp, file) != 0) {
        remove(tmp);
        LOG("prefs: could not save %s", file);
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

cJSON *prefs_json(void)
{
    cJSON *o = cJSON_CreateObject();
    pthread_mutex_lock(&lock);
    for (int i = 0; i < COUNT; i++)
        cJSON_AddNumberToObject(o, prefs[i].key, effective_value(&prefs[i]));
    pthread_mutex_unlock(&lock);
    return o;
}
