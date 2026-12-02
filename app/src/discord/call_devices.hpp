// SPDX-License-Identifier: AGPL-3.0-or-later
// Settings > Voice "Call output" and "Call input": the exact device for each direction, chosen
// independently (core prefs audio_out_device / audio_in_device, src/audio_route.h).
// Header-only so the Settings host test needs no new link inputs.
#pragma once

#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "../../../src/audio_route.h"
#include "discord/audio_probe.hpp"
#include "discord/model.hpp"

namespace discord
{

struct CallDevice
{
    int device = 0;      // AUDIO_OUT_* or AUDIO_IN_*
    int vid = 0, pid = 0; // USB audio only
    std::string name;
    bool connected = true; // false: the saved USB device, shown while unplugged
};

// The stored choice. A core that has the device prefs reports them (Prefs::audio_*_device, -1 when
// unknown to the app); an older core, or an app without those fields, derives the device from the
// older keys exactly as the core does. An unknown id (a newer core) reads as Automatic.
template <class P>
int call_out_device(const P &p)
{
    if constexpr (requires { p.audio_out_device; })
        if (p.audio_out_device >= 0)
            return p.audio_out_device < AUDIO_OUT_COUNT ? p.audio_out_device : AUDIO_OUT_AUTO;
    return audio_out_from_legacy(p.speaker, p.discord_audio_target);
}

template <class P>
int call_in_device(const P &p)
{
    if constexpr (requires { p.audio_in_device; })
        if (p.audio_in_device >= 0)
            return p.audio_in_device < AUDIO_IN_COUNT ? p.audio_in_device : AUDIO_IN_AUTO;
    return audio_in_from_legacy(p.microphone);
}

inline std::string usb_call_name(const UsbAudioDevice &d)
{
    if (!d.name.empty()) return d.name;
    char id[32];
    std::snprintf(id, sizeof id, "USB audio %04x:%04x", d.vid, d.pid);
    return id;
}

// What the call is using right now (empty outside a call or when unknown): from the core's
// effective route (/api/voice speaker/microphone "effective") and, on the app/relay route, the port.
inline std::string call_device_active(const Snapshot &s, bool input)
{
    if (!s.voice.active()) return {};
    const AudioRoute &route = input ? s.voice.microphone : s.voice.speaker;
    if (route.effective == "bluetooth") return s.bt.name.empty() ? "Bluetooth headset" : s.bt.name;
    if (route.effective == "usb_headset")
    {
        for (const auto &d : s.voice.usb_devices)
            if (input ? d.active_in : d.active_out) return usb_call_name(d);
        return input ? audio_in_name(AUDIO_IN_USB) : audio_out_name(AUDIO_OUT_USB);
    }
    if (input) return audio_in_name(AUDIO_IN_CONTROLLER); // app, relay, controller: the PS5 chat mic
    // app/relay: the port follows the chosen device; Automatic keeps the stored port.
    const int out = call_out_device(s.prefs);
    if (out == AUDIO_OUT_CONTROLLER || out == AUDIO_OUT_PAD_SPEAKER) return audio_out_name(out);
    if (out == AUDIO_OUT_AUTO && s.prefs.discord_audio_target == 1) return audio_out_name(AUDIO_OUT_CONTROLLER);
    return audio_out_name(AUDIO_OUT_TV);
}

// The choices, Automatic first, with real names: the PS5's own ports, then the Bluetooth headset
// and each USB audio device the core can use (same filter as the call screen's picker).
inline std::vector<CallDevice> call_devices(const Snapshot &s, bool input)
{
    std::vector<CallDevice> out;
    out.push_back({input ? int{AUDIO_IN_AUTO} : int{AUDIO_OUT_AUTO}, 0, 0, "Automatic"});
    if (input)
        out.push_back({AUDIO_IN_CONTROLLER, 0, 0, audio_in_name(AUDIO_IN_CONTROLLER)});
    else
        for (int d : {AUDIO_OUT_TV, AUDIO_OUT_CONTROLLER, AUDIO_OUT_PAD_SPEAKER})
            // The controller-speaker port only when the probe did not refuse it (or it is the saved
            // choice, so the list still shows what is stored; the core falls back from it, logged).
            if (d != AUDIO_OUT_PAD_SPEAKER || pad_speaker_probe.load(std::memory_order_relaxed) != probe_unavailable ||
                call_out_device(s.prefs) == AUDIO_OUT_PAD_SPEAKER)
                out.push_back({d, 0, 0, audio_out_name(d)});
    const bool bt_mic_ok = s.bt.mic != "failed" && s.bt.mic != "console";
    if (!s.bt.name.empty() && (!input || bt_mic_ok))
        out.push_back({input ? int{AUDIO_IN_BLUETOOTH} : int{AUDIO_OUT_BLUETOOTH}, 0, 0,
                       input ? s.bt.name + " mic" : s.bt.name});
    const int usb = input ? int{AUDIO_IN_USB} : int{AUDIO_OUT_USB};
    for (const auto &d : s.voice.usb_devices)
        if ((input ? d.record : d.play) && s.prefs.usb_headset != 3 &&
            (!d.ps5 || s.prefs.usb_headset == 1 || s.prefs.usb_headset == 2))
            out.push_back({usb, d.vid, d.pid, usb_call_name(d) + (input ? " mic" : "")});
    // The saved USB device stays listed (and selected) while it is unplugged.
    const int vid = input ? s.prefs.usb_in_vid : s.prefs.usb_out_vid;
    const int pid = input ? s.prefs.usb_in_pid : s.prefs.usb_out_pid;
    if ((input ? call_in_device(s.prefs) : call_out_device(s.prefs)) == usb && (vid || pid) &&
        std::none_of(out.begin(), out.end(), [&](const CallDevice &d) { return d.device == usb && d.vid == vid && d.pid == pid; }))
    {
        char id[48];
        std::snprintf(id, sizeof id, "USB audio %04x:%04x (not connected)", vid, pid);
        out.push_back({usb, vid, pid, id, false});
    }
    const std::string active = call_device_active(s, input);
    if (!active.empty() && (input ? call_in_device(s.prefs) : call_out_device(s.prefs)) == 0)
        out[0].name += " (" + active + ")";
    return out;
}

// Index of the saved choice in call_devices(); 0 (Automatic) when it is not listed, e.g. a
// Bluetooth headset that is not connected: the core falls back to Automatic for it too.
inline int call_device_selected(const Snapshot &s, bool input, const std::vector<CallDevice> &devices)
{
    const int choice = input ? call_in_device(s.prefs) : call_out_device(s.prefs);
    const int usb = input ? int{AUDIO_IN_USB} : int{AUDIO_OUT_USB};
    const int vid = input ? s.prefs.usb_in_vid : s.prefs.usb_out_vid;
    const int pid = input ? s.prefs.usb_in_pid : s.prefs.usb_out_pid;
    for (std::size_t i = 0; i < devices.size(); ++i)
        if (devices[i].device == choice && (choice != usb || (devices[i].vid == vid && devices[i].pid == pid)))
            return static_cast<int>(i);
    return 0;
}

// The prefs to send for a pick, in order: the USB id first, then the older keys (an older core
// accepts those and refuses the new one harmlessly), then the device itself, last, so a newer core
// ends on exactly this device.
inline std::vector<std::pair<const char *, int>> call_device_prefs(bool input, const CallDevice &d)
{
    std::vector<std::pair<const char *, int>> out;
    if (input)
    {
        if (d.device == AUDIO_IN_USB) out.insert(out.end(), {{"usb_in_vid", d.vid}, {"usb_in_pid", d.pid}});
        out.push_back({"microphone", audio_in_to_legacy(d.device)});
        out.push_back({"audio_in_device", d.device});
        return out;
    }
    if (d.device == AUDIO_OUT_USB) out.insert(out.end(), {{"usb_out_vid", d.vid}, {"usb_out_pid", d.pid}});
    int speaker = 0, target = -1;
    audio_out_to_legacy(d.device, &speaker, &target);
    out.push_back({"speaker", speaker});
    if (target >= 0) out.push_back({"discord_audio_target", target});
    out.push_back({"audio_out_device", d.device});
    return out;
}

} // namespace discord
