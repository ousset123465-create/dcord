// SPDX-License-Identifier: AGPL-3.0-or-later
// Per-device call audio (src/audio_route.h): pref parsing/persistence through the real prefs.c,
// backwards compatibility with speaker/microphone/discord_audio_target, the routing decision for
// every output x input pair, and unknown values falling back to Automatic with a log line.
#include "../src/audio_route.h"
#include "../src/prefs.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char last_log[256];
static int log_lines;
void log_printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(last_log, sizeof last_log, format, args);
    va_end(args);
    ++log_lines;
    printf("  LOG: %s\n", last_log);
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

static int file_has(const char *path, const char *line)
{
    char buf[4096];
    FILE *f = fopen(path, "r");
    assert(f);
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return strstr(buf, line) != NULL;
}

// Expected route for each device: legacy speaker choice and port, and legacy microphone choice.
static const struct { int out, speaker, port, flags; const char *name; } outs[] = {
    {AUDIO_OUT_AUTO, ROUTE_PICK_AUTO, AUDIO_PORT_MAIN, 0, "Automatic"},
    {AUDIO_OUT_TV, ROUTE_PICK_APP, AUDIO_PORT_MAIN, 0, "Console default (PS5 Settings)"},
    {AUDIO_OUT_CONTROLLER, ROUTE_PICK_APP, AUDIO_PORT_PERSONAL, AUDIO_RELAY_PERSONAL, "Controller (headphones or speaker)"},
    {AUDIO_OUT_PAD_SPEAKER, ROUTE_PICK_APP, AUDIO_PORT_PADSPK, AUDIO_RELAY_PERSONAL | AUDIO_RELAY_PADSPK, "Controller speaker only"},
    {AUDIO_OUT_BLUETOOTH, ROUTE_PICK_BT, AUDIO_PORT_MAIN, 0, "Bluetooth headset"},
    {AUDIO_OUT_USB, ROUTE_PICK_USB, AUDIO_PORT_MAIN, 0, "USB audio device"},
};
static const struct { int in, microphone; const char *name; } ins[] = {
    {AUDIO_IN_AUTO, ROUTE_PICK_AUTO, "Automatic"},
    {AUDIO_IN_CONTROLLER, ROUTE_PICK_APP, "Console microphone (PS5 Settings)"},
    {AUDIO_IN_BLUETOOTH, ROUTE_PICK_BT, "Bluetooth headset mic"},
    {AUDIO_IN_USB, ROUTE_PICK_USB, "USB audio device mic"},
};

static void decision_matrix(void)
{
    int pairs = 0;
    for (unsigned o = 0; o < sizeof outs / sizeof *outs; o++)
        for (unsigned i = 0; i < sizeof ins / sizeof *ins; i++) {
            audio_route r;
            // The stored target must not leak into an explicit device (target 1 = old Controller).
            audio_route_decide(outs[o].out, ins[i].in, ROUTE_PICK_APP, outs[o].out == AUDIO_OUT_AUTO ? 0 : 1,
                               ROUTE_PICK_BT, &r);
            assert(r.out_device == outs[o].out && r.in_device == ins[i].in);
            assert(r.speaker == outs[o].speaker && r.microphone == ins[i].microphone);
            assert(r.out_port == outs[o].port && r.relay_flags == outs[o].flags);
            assert(r.in_type == AUDIO_IN_TYPE_VOICE_CHAT && !r.out_fallback && !r.in_fallback);
            assert(!strcmp(audio_out_name(outs[o].out), outs[o].name) && !strcmp(audio_in_name(ins[i].in), ins[i].name));
            ++pairs;
        }
    assert(pairs == 24);
    // The owner's four setups, spelled out.
    audio_route r;
    audio_route_decide(AUDIO_OUT_TV, AUDIO_IN_CONTROLLER, 0, 0, 0, &r); // controller mic + TV speakers
    assert(r.speaker == ROUTE_PICK_APP && r.out_port == AUDIO_PORT_MAIN && r.relay_flags == 0);
    assert(r.microphone == ROUTE_PICK_APP && r.in_type == AUDIO_IN_TYPE_VOICE_CHAT); // pad mic, TV keeps the call
    assert(r.speaker != ROUTE_PICK_USB_CONTROLLER && r.microphone != ROUTE_PICK_USB_CONTROLLER); // no pad takeover
    audio_route_decide(AUDIO_OUT_CONTROLLER, AUDIO_IN_CONTROLLER, 0, 0, 0, &r); // controller mic + controller audio
    assert(r.out_port == AUDIO_PORT_PERSONAL && r.relay_flags == AUDIO_RELAY_PERSONAL && r.microphone == ROUTE_PICK_APP);
    audio_route_decide(AUDIO_OUT_USB, AUDIO_IN_USB, 0, 0, 0, &r); // full USB headset
    assert(r.speaker == ROUTE_PICK_USB && r.microphone == ROUTE_PICK_USB);
    audio_route_decide(AUDIO_OUT_TV, AUDIO_IN_USB, 0, 0, 0, &r); // USB headset mic + TV speakers
    assert(r.speaker == ROUTE_PICK_APP && r.out_port == AUDIO_PORT_MAIN && r.microphone == ROUTE_PICK_USB);
    printf("decision: 6 outputs x 4 inputs = %d pairs, plus the 4 owner setups\n", pairs);
}

static void legacy_mapping(void)
{
    // Every older combination maps to a device and back to the same keys.
    for (int speaker = 0; speaker <= 4; speaker++)
        for (int target = 0; target <= 1; target++) {
            int out = audio_out_from_legacy(speaker, target), s, t;
            audio_out_to_legacy(out, &s, &t);
            assert(s == (speaker == 2 ? 1 : speaker)); // parked USB controller reads as TV / Controller
            if (speaker == 1 || speaker == 2) assert(t == target);
            audio_route r;
            audio_route_decide(AUDIO_OUT_LEGACY, AUDIO_IN_LEGACY, speaker, target, speaker, &r);
            assert(r.speaker == s && r.out_device == out);
            // The relay port is exactly what discord_audio_target asked before (bit 2 or nothing).
            assert(r.relay_flags == (target == 1 && (speaker <= 2) ? AUDIO_RELAY_PERSONAL : 0));
            assert(audio_route_relay_flags(AUDIO_OUT_LEGACY, speaker, target) == r.relay_flags);
            assert(r.microphone == (speaker == 2 ? 1 : speaker));
        }
    assert(audio_out_from_legacy(1, 0) == AUDIO_OUT_TV && audio_out_from_legacy(1, 1) == AUDIO_OUT_CONTROLLER);
    assert(audio_out_from_legacy(0, 1) == AUDIO_OUT_AUTO && audio_out_from_legacy(3, 0) == AUDIO_OUT_BLUETOOTH);
    assert(audio_out_from_legacy(4, 1) == AUDIO_OUT_USB && audio_in_from_legacy(2) == AUDIO_IN_CONTROLLER);
    assert(audio_in_from_legacy(3) == AUDIO_IN_BLUETOOTH && audio_in_from_legacy(4) == AUDIO_IN_USB);
    puts("legacy: speaker 0..4 x discord_audio_target 0..1 and microphone 0..4 round-trip; relay bits unchanged");
}

static void unknown_falls_back(void)
{
    audio_route r;
    int before = log_lines;
    audio_route_decide(9, AUDIO_IN_CONTROLLER, 0, 0, 0, &r);
    assert(r.out_fallback && r.out_device == AUDIO_OUT_AUTO && r.speaker == ROUTE_PICK_AUTO && !r.in_fallback);
    assert(log_lines == before + 1 && strstr(last_log, "unknown output device 9, using Automatic"));
    audio_route_decide(9, AUDIO_IN_CONTROLLER, 0, 0, 0, &r); // the same bad value logs once
    assert(log_lines == before + 1 && r.out_fallback);
    audio_route_decide(AUDIO_OUT_TV, 7, 0, 0, 0, &r);
    assert(r.in_fallback && r.in_device == AUDIO_IN_AUTO && r.microphone == ROUTE_PICK_AUTO && !r.out_fallback);
    assert(r.out_port == AUDIO_PORT_MAIN && log_lines == before + 2 && strstr(last_log, "unknown input device 7"));
    audio_route_decide(-5, -9, 0, 0, 0, &r);
    assert(r.out_fallback && r.in_fallback && log_lines == before + 4);
    assert(audio_route_relay_flags(42, 1, 1) == AUDIO_RELAY_PERSONAL); // unknown output: Automatic, stored port
    assert(!strcmp(audio_out_name(42), "Unknown") && !strcmp(audio_in_name(-3), "Unknown"));
    puts("unknown: out-of-range output/input -> Automatic, one log line per distinct value");
}

static void prefs_roundtrip(void)
{
    char directory[] = "/tmp/audio-route-test-XXXXXX", path[256];
    assert(mkdtemp(directory));
    snprintf(path, sizeof path, "%s/prefs-00000001", directory);

    // Fresh user: Automatic both ways, reported as 0 (never -1).
    prefs_load(directory, 1);
    assert(prefs_get("audio_out_device") == AUDIO_OUT_AUTO && prefs_get("audio_in_device") == AUDIO_IN_AUTO);
    cJSON *json = prefs_json();
    assert(cJSON_GetNumberValue(cJSON_GetObjectItem(json, "audio_out_device")) == 0);
    cJSON_Delete(json);

    // Bounds: -1 (follow the older keys) .. last id; nothing past it.
    assert(prefs_set("audio_out_device", AUDIO_OUT_COUNT) == -1 && prefs_set("audio_out_device", -2) == -1);
    assert(prefs_set("audio_in_device", AUDIO_IN_COUNT) == -1 && prefs_set("audio_in_device", -2) == -1);

    // Each output device persists and writes the older keys through.
    for (unsigned o = 0; o < sizeof outs / sizeof *outs; o++) {
        assert(prefs_set("audio_out_device", outs[o].out) == 0);
        prefs_load(directory, 1); // from the file
        assert(prefs_get("audio_out_device") == outs[o].out && prefs_get("speaker") == outs[o].speaker);
        if (outs[o].out <= AUDIO_OUT_PAD_SPEAKER)
            assert(prefs_get("discord_audio_target") == (outs[o].port == AUDIO_PORT_MAIN ? 0 : 1));
        audio_route r;
        audio_route_decide(prefs_get("audio_out_device"), prefs_get("audio_in_device"), prefs_get("speaker"),
                           prefs_get("discord_audio_target"), prefs_get("microphone"), &r);
        assert(r.relay_flags == outs[o].flags);
    }
    for (unsigned i = 0; i < sizeof ins / sizeof *ins; i++) {
        assert(prefs_set("audio_in_device", ins[i].in) == 0);
        prefs_load(directory, 1);
        assert(prefs_get("audio_in_device") == ins[i].in && prefs_get("microphone") == ins[i].microphone);
    }
    // Independent: changing the input never moves the output, and the reverse.
    assert(prefs_set("audio_out_device", AUDIO_OUT_TV) == 0 && prefs_set("audio_in_device", AUDIO_IN_CONTROLLER) == 0);
    assert(prefs_set("audio_in_device", AUDIO_IN_USB) == 0 && prefs_get("audio_out_device") == AUDIO_OUT_TV);
    assert(prefs_set("audio_out_device", AUDIO_OUT_PAD_SPEAKER) == 0 && prefs_get("audio_in_device") == AUDIO_IN_USB);
    assert(prefs_get("speaker") == 1 && prefs_get("discord_audio_target") == 1 && prefs_get("microphone") == 4);

    // An older client writing the older keys: Controller speaker survives a matching write
    // (voice_audio.c relay pick sets speaker 1), a different one makes the device follow.
    assert(prefs_set("speaker", 1) == 0 && prefs_get("audio_out_device") == AUDIO_OUT_PAD_SPEAKER);
    assert(prefs_set("discord_audio_target", 0) == 0 && prefs_get("audio_out_device") == AUDIO_OUT_TV);
    assert(prefs_set("discord_audio_target", 1) == 0 && prefs_get("audio_out_device") == AUDIO_OUT_CONTROLLER);
    assert(prefs_set("speaker", 3) == 0 && prefs_get("audio_out_device") == AUDIO_OUT_BLUETOOTH);
    assert(prefs_set("microphone", 1) == 0 && prefs_get("audio_in_device") == AUDIO_IN_CONTROLLER);
    assert(prefs_set("microphone", 4) == 0 && prefs_get("audio_in_device") == AUDIO_IN_USB);
    prefs_load(directory, 1);
    assert(prefs_get("audio_out_device") == AUDIO_OUT_BLUETOOTH && prefs_get("audio_in_device") == AUDIO_IN_USB);
    assert(file_has(path, "audio_out_device -1\n")); // stored as "follow the older keys"

    // A prefs file from before this change: no device lines. Old "Discord audio: Controller" with
    // TV / Controller keeps playing on PERSONAL and reads as the Controller device.
    write_file(path, "speaker 1\nmicrophone 1\ndiscord_audio_target 1\n");
    prefs_load(directory, 1);
    assert(prefs_get("audio_out_device") == AUDIO_OUT_CONTROLLER && prefs_get("audio_in_device") == AUDIO_IN_CONTROLLER);
    assert(audio_route_relay_flags(prefs_get("audio_out_device"), prefs_get("speaker"),
                                   prefs_get("discord_audio_target")) == AUDIO_RELAY_PERSONAL);
    // Old Automatic + Controller target: still Automatic, and the app/relay route keeps PERSONAL.
    write_file(path, "speaker 0\nmicrophone 0\ndiscord_audio_target 1\n");
    prefs_load(directory, 1);
    assert(prefs_get("audio_out_device") == AUDIO_OUT_AUTO);
    assert(audio_route_relay_flags(prefs_get("audio_out_device"), prefs_get("speaker"),
                                   prefs_get("discord_audio_target")) == AUDIO_RELAY_PERSONAL);
    // ... and choosing Automatic with the new control plays on the console.
    assert(prefs_set("audio_out_device", AUDIO_OUT_AUTO) == 0 && prefs_get("discord_audio_target") == 0);
    // Old parked USB controller (2) reads as TV / Controller.
    write_file(path, "speaker 2\nmicrophone 2\n");
    prefs_load(directory, 1);
    assert(prefs_get("audio_out_device") == AUDIO_OUT_TV && prefs_get("audio_in_device") == AUDIO_IN_CONTROLLER);
    // A file from a newer build with an unknown device id: ignored on load (stays -1 -> older keys).
    write_file(path, "speaker 3\naudio_out_device 17\naudio_in_device 9\nmicrophone 3\n");
    prefs_load(directory, 1);
    assert(prefs_get("audio_out_device") == AUDIO_OUT_BLUETOOTH && prefs_get("audio_in_device") == AUDIO_IN_BLUETOOTH);

    assert(unlink(path) == 0);
    assert(rmdir(directory) == 0);
    puts("prefs: defaults, bounds, persistence of every device, independence, write-through, old files, newer ids");
}

int main(void)
{
    decision_matrix();
    legacy_mapping();
    unknown_falls_back();
    prefs_roundtrip();
    puts("PASS: audio route (per-device call output/input, compatibility with discord_audio_target)");
    return 0;
}
