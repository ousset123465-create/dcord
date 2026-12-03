// SPDX-License-Identifier: AGPL-3.0-or-later
// Per-device call audio routing: the call's OUTPUT device and its INPUT device are chosen
// independently (prefs audio_out_device / audio_in_device), like Discord on a desktop.
// Pure mapping and decision code: no SDK, no prefs lock, host-tested (tests/audio_route.c).
//
// The two new prefs are the primary control. The older keys stay readable and in step:
//   speaker / microphone     route choice for voice_audio.c (0 Auto, 1 app/relay, 2 parked
//                            USB controller, 3 Bluetooth, 4 USB audio)
//   discord_audio_target     relay port: 0 MAIN, 1 PERSONAL
// A device pref of -1 means "not chosen with the new control yet": its value is derived from
// the older keys, so a prefs file from before this change keeps behaving exactly as it did.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// audio_out_device values. The ids are persisted: append, never renumber.
enum {
    AUDIO_OUT_LEGACY = -1,      // follow speaker + discord_audio_target (older prefs files)
    AUDIO_OUT_AUTO = 0,         // Automatic: USB audio, then Bluetooth, then the TV
    AUDIO_OUT_TV = 1,           // console default, sceAudioOut MAIN: the PS5 picks the device (Settings > Sound)
    AUDIO_OUT_CONTROLLER = 2,   // controller headphones or speaker, sceAudioOut PERSONAL (proven: Go Live)
    AUDIO_OUT_PAD_SPEAKER = 3,  // controller's built-in speaker only, sceAudioOut PADSPK (HYPOTHESIS)
    AUDIO_OUT_BLUETOOTH = 4,    // the core's Bluetooth headset
    AUDIO_OUT_USB = 5,          // the core's USB audio device usb_out_vid:usb_out_pid
    AUDIO_OUT_COUNT = 6
};

// audio_in_device values. Persisted: append, never renumber.
enum {
    AUDIO_IN_LEGACY = -1,       // follow microphone (older prefs files)
    AUDIO_IN_AUTO = 0,          // Automatic: follows the output's headset, else the controller mic
    AUDIO_IN_CONTROLLER = 1,    // the PS5 chat mic, sceAudioIn type 0 (VoiceChat): the controller mic
                                // unless the PS5 itself picked a headset mic (HYPOTHESIS, see table)
    AUDIO_IN_BLUETOOTH = 2,     // the core's Bluetooth headset mic
    AUDIO_IN_USB = 3,           // the core's USB audio device usb_in_vid:usb_in_pid
    AUDIO_IN_COUNT = 4
};

// sceAudioOutOpen "type" (port) values; the SDK headers have no enum. Values from shadPS4
// src/core/libraries/audio/audioout.h OrbisAudioOutPort: Main 0, Bgm 1, Voice 2, Personal 3,
// PadSpk 4, Audio3d 126, Aux 127. MAIN and PERSONAL are proven on the console (relay_worker.inc);
// PADSPK on a PS5 is a HYPOTHESIS until the probe log shows it opening.
enum { AUDIO_PORT_MAIN = 0, AUDIO_PORT_PERSONAL = 3, AUDIO_PORT_PADSPK = 4 };
// sceAudioInOpen "type" values (shadPS4 audioin.h OrbisAudioInType): VoiceChat 0, General 1,
// VoiceRecognition 5. The app and the relay have always opened 0.
enum { AUDIO_IN_TYPE_VOICE_CHAT = 0, AUDIO_IN_TYPE_GENERAL = 1, AUDIO_IN_TYPE_VOICE_RECOGNITION = 5 };

// The relay's 'C' frame port bits (src/voice_relay.h framing; overlay relay_worker.inc reads them).
// Bit 2 asks for PERSONAL (unchanged). Bit 3 asks for PADSPK and is always sent with bit 2, so an
// overlay that predates it opens PERSONAL instead: still the controller.
#define AUDIO_RELAY_PERSONAL 4
#define AUDIO_RELAY_PADSPK 8

// Legacy speaker/microphone route choices (src/prefs.c comment, voice_audio.c picked_owner).
enum { ROUTE_PICK_AUTO = 0, ROUTE_PICK_APP = 1, ROUTE_PICK_USB_CONTROLLER = 2, ROUTE_PICK_BT = 3, ROUTE_PICK_USB = 4 };

typedef struct {
    int out_device, in_device;     // after normalisation: never LEGACY, never unknown
    int speaker, microphone;       // the route choices voice_audio.c external_select uses
    int out_port;                  // sceAudioOut port when the app/relay route plays the call
    int relay_flags;               // the 'C' frame port bits for that port
    int in_type;                   // sceAudioIn type when the app/relay route captures the mic
    int out_fallback, in_fallback; // 1: the requested value was unknown, Automatic was used
} audio_route;

// The routing decision. out_device/in_device as stored or as prefs_get reports them (LEGACY or
// unknown allowed); legacy_* are the older keys, used for LEGACY and for the port while output is
// Automatic (an explicit Automatic stored discord_audio_target 0, see prefs.c). Unknown values
// fall back to Automatic with one LOG line per distinct bad value.
void audio_route_decide(int out_device, int in_device, int legacy_speaker, int legacy_target,
                        int legacy_microphone, audio_route *route);

// The relay 'C' port bits for a stored output device (the only thing relay_controls needs).
int audio_route_relay_flags(int out_device, int legacy_speaker, int legacy_target);

// ---- pure mappings, shared with the app (app/src/discord/call_devices.hpp) ----
// Older keys -> device: speaker 2 (parked USB controller) reads as 1, as prefs.c does.
// Device -> older keys: *target is -1 when the device does not decide the port.
// Names: stable English names for logs and Settings fallbacks.
static inline int audio_out_from_legacy(int speaker, int target)
{
    switch (speaker) {
    case ROUTE_PICK_APP:
    case ROUTE_PICK_USB_CONTROLLER: // parked: reads as TV / Controller (prefs.c effective_value)
        return target == 1 ? AUDIO_OUT_CONTROLLER : AUDIO_OUT_TV;
    case ROUTE_PICK_BT: return AUDIO_OUT_BLUETOOTH;
    case ROUTE_PICK_USB: return AUDIO_OUT_USB;
    default: return AUDIO_OUT_AUTO;
    }
}

static inline int audio_in_from_legacy(int microphone)
{
    switch (microphone) {
    case ROUTE_PICK_APP:
    case ROUTE_PICK_USB_CONTROLLER: return AUDIO_IN_CONTROLLER;
    case ROUTE_PICK_BT: return AUDIO_IN_BLUETOOTH;
    case ROUTE_PICK_USB: return AUDIO_IN_USB;
    default: return AUDIO_IN_AUTO;
    }
}

static inline void audio_out_to_legacy(int out_device, int *speaker, int *target)
{
    int s = ROUTE_PICK_AUTO, t = -1;
    switch (out_device) {
    case AUDIO_OUT_AUTO: s = ROUTE_PICK_AUTO; t = 0; break; // a fresh Automatic plays on the console
    case AUDIO_OUT_TV: s = ROUTE_PICK_APP; t = 0; break;
    case AUDIO_OUT_CONTROLLER:
    case AUDIO_OUT_PAD_SPEAKER: s = ROUTE_PICK_APP; t = 1; break; // older readers see PERSONAL
    case AUDIO_OUT_BLUETOOTH: s = ROUTE_PICK_BT; break;
    case AUDIO_OUT_USB: s = ROUTE_PICK_USB; break;
    default: break;
    }
    if (speaker) *speaker = s;
    if (target) *target = t;
}

static inline int audio_in_to_legacy(int in_device)
{
    switch (in_device) {
    case AUDIO_IN_CONTROLLER: return ROUTE_PICK_APP;
    case AUDIO_IN_BLUETOOTH: return ROUTE_PICK_BT;
    case AUDIO_IN_USB: return ROUTE_PICK_USB;
    default: return ROUTE_PICK_AUTO;
    }
}

static inline const char *audio_out_name(int out_device)
{
    switch (out_device) {
    case AUDIO_OUT_AUTO: return "Automatic";
    case AUDIO_OUT_TV: return "Console default (PS5 Settings)";
    case AUDIO_OUT_CONTROLLER: return "Controller (headphones or speaker)";
    case AUDIO_OUT_PAD_SPEAKER: return "Controller speaker only";
    case AUDIO_OUT_BLUETOOTH: return "Bluetooth headset";
    case AUDIO_OUT_USB: return "USB audio device";
    default: return "Unknown";
    }
}

static inline const char *audio_in_name(int in_device)
{
    switch (in_device) {
    case AUDIO_IN_AUTO: return "Automatic";
    case AUDIO_IN_CONTROLLER: return "Console microphone (PS5 Settings)";
    case AUDIO_IN_BLUETOOTH: return "Bluetooth headset mic";
    case AUDIO_IN_USB: return "USB audio device mic";
    default: return "Unknown";
    }
}

#ifdef __cplusplus
}
#endif
