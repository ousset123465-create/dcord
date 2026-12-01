// SPDX-License-Identifier: AGPL-3.0-or-later
#include "audio_route.h"

#include <limits.h>
#include <stdatomic.h>

#include "log.h"

// One line per distinct bad value: external_select runs on every route change.
static atomic_int logged_out = INT_MIN, logged_in = INT_MIN;

void audio_route_decide(int out_device, int in_device, int legacy_speaker, int legacy_target,
                        int legacy_microphone, audio_route *r)
{
    *r = (audio_route){0};
    int out = out_device == AUDIO_OUT_LEGACY ? audio_out_from_legacy(legacy_speaker, legacy_target) : out_device;
    int in = in_device == AUDIO_IN_LEGACY ? audio_in_from_legacy(legacy_microphone) : in_device;
    if (out < 0 || out >= AUDIO_OUT_COUNT) {
        if (atomic_exchange(&logged_out, out) != out)
            LOG("audio route: unknown output device %d, using Automatic", out);
        out = AUDIO_OUT_AUTO;
        r->out_fallback = 1;
    }
    if (in < 0 || in >= AUDIO_IN_COUNT) {
        if (atomic_exchange(&logged_in, in) != in)
            LOG("audio route: unknown input device %d, using Automatic", in);
        in = AUDIO_IN_AUTO;
        r->in_fallback = 1;
    }
    r->out_device = out;
    r->in_device = in;
    int target;
    audio_out_to_legacy(out, &r->speaker, &target);
    r->microphone = audio_in_to_legacy(in);
    // Automatic that lands on the app/relay route keeps the stored port: choosing Automatic with
    // the new control stores discord_audio_target 0 (console), an older prefs file keeps its own.
    if (out == AUDIO_OUT_AUTO)
        target = legacy_target == 1 ? 1 : 0;
    r->out_port = out == AUDIO_OUT_PAD_SPEAKER ? AUDIO_PORT_PADSPK
                  : target == 1 ? AUDIO_PORT_PERSONAL : AUDIO_PORT_MAIN;
    r->relay_flags = r->out_port == AUDIO_PORT_PADSPK ? (AUDIO_RELAY_PERSONAL | AUDIO_RELAY_PADSPK)
                     : r->out_port == AUDIO_PORT_PERSONAL ? AUDIO_RELAY_PERSONAL : 0;
    // The mic always uses the PS5 chat-mic type: capture never touches the output port, so the
    // controller mic keeps working while the call plays on the TV (no pad takeover).
    r->in_type = AUDIO_IN_TYPE_VOICE_CHAT;
}

int audio_route_relay_flags(int out_device, int legacy_speaker, int legacy_target)
{
    audio_route r;
    audio_route_decide(out_device, AUDIO_IN_AUTO, legacy_speaker, legacy_target, ROUTE_PICK_AUTO, &r);
    return r.relay_flags;
}
