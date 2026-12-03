// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise call popup navigation and the preference requests it emits.
#include "../app/src/screens/voice.cpp"
#include <cassert>
#include <cstdio>

// The call view resolves faces through find_user (the app links sample.cpp's or the real one).
namespace discord
{
const User *find_user(const Snapshot &snapshot, const std::string &id)
{
    if (snapshot.me.id == id)
        return &snapshot.me;
    for (const User &user : snapshot.friends)
        if (user.id == id)
            return &user;
    return nullptr;
}
} // namespace discord

int main()
{
    hui::ui::Fonts fonts;
    hui::app::ArtSet art;
    screens::Ink ink{fonts, art};
    screens::VoiceRoom room(ink);
    discord::Snapshot s;
    s.voice.state = discord::VoiceState::connected;
    s.voice.controller_available = true;
    s.voice.usb_devices = {{1, 2, "USB mic", false, true, false, false, ""},
                           {3, 4, "USB DAC", true, false, false, false, ""}};
    hui::ui::Feedback feedback;
    std::vector<discord::Request> requests;
    int scans = 0;
    auto press = [&](hui::Action action) {
        hui::InputFrame input;
        input.pressed = hui::action_bit(action);
        const bool stay = room.update(s, input, 0.0f, feedback, requests);
        // The panel's USB scan is counted, apart from what a pick sends.
        for (auto it = requests.begin(); it != requests.end();)
            if (it->kind == discord::Request::Kind::audio_scan) ++scans, it = requests.erase(it);
            else ++it;
        return stay;
    };
    auto move = [&](hui::Direction direction) {
        hui::InputFrame input;
        input.nav = direction;
        assert(room.update(s, input, 0.0f, feedback, requests));
    };
    room.open("call");
    move(hui::Direction::right); move(hui::Direction::right);
    assert(press(hui::Action::confirm)); // Audio panel, then Call input: Automatic, Controller mic, USB mic.
    assert(scans == 1); // opening the panel scans once
    assert(press(hui::Action::confirm));
    assert(scans == 1);
    assert(press(hui::Action::west)); // Refresh: one more
    assert(scans == 2 && requests.empty());
    move(hui::Direction::down); move(hui::Direction::down);
    assert(press(hui::Action::confirm));
    // Same prefs as Settings > Voice (call_device_prefs): USB id, the older key, then the device.
    assert(requests.size() == 4);
    assert(requests[0].kind == discord::Request::Kind::set_pref && requests[0].content == "usb_in_vid" && requests[0].value == 1);
    assert(requests[1].content == "usb_in_pid" && requests[1].value == 2);
    assert(requests[2].content == "microphone" && requests[2].value == 4);
    assert(requests[3].content == "audio_in_device" && requests[3].value == AUDIO_IN_USB);
    for (const auto& request : requests) s.prefs.set(request.content, request.value);
    requests.clear();
    // Call output: Automatic, TV / console, Controller, Controller speaker only (not probed on the
    // host), DAC.
    move(hui::Direction::down);
    assert(press(hui::Action::confirm));
    for (int i = 0; i < 4; ++i) move(hui::Direction::down);
    assert(press(hui::Action::confirm));
    assert(requests.size() == 4 && requests[0].content == "usb_out_vid" && requests[0].value == 3);
    assert(requests[1].content == "usb_out_pid" && requests[1].value == 4);
    assert(requests[2].content == "speaker" && requests[2].value == 4);
    assert(requests[3].content == "audio_out_device" && requests[3].value == AUDIO_OUT_USB);
    for (const auto& request : requests) s.prefs.set(request.content, request.value);
    assert(s.prefs.usb_in_vid == 1 && s.prefs.usb_in_pid == 2);
    requests.clear();
    assert(press(hui::Action::confirm)); // Reopen Output (on the DAC); device disappears while focused.
    s.voice.controller_available = false;
    s.voice.usb_devices.clear();
    s.prefs.usb_out_vid = s.prefs.usb_out_pid = 0; // nothing saved to keep listed as "(not connected)"
    s.prefs.overlay = true;
    assert(press(hui::Action::confirm)); // Clamped to the last console port, no stale USB identity.
    assert(!requests.empty() && requests.back().content == "audio_out_device" &&
           requests.back().value == AUDIO_OUT_PAD_SPEAKER);
    for (const auto& request : requests) assert(request.content != "usb_out_vid" && request.content != "usb_out_pid");
    assert(press(hui::Action::back)); // Close panel, keep call screen.
    assert(!press(hui::Action::back)); // Leave screen; call continues.
    room.open("call"); // Reopening resets popup and control focus.
    requests.clear();
    assert(press(hui::Action::confirm));
    assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::voice_set);
    for (bool user_mute : {false, true}) {
        for (bool system_mute : {false, true}) {
            s.voice.muted = user_mute;
            s.voice.system_mute = system_mute;
            for (auto action : {hui::Action::confirm, hui::Action::west}) {
                requests.clear();
                assert(press(action));
                assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::voice_set);
                assert(requests[0].mute == !(user_mute || system_mute));
            }
        }
    }
    s.voice.muted = s.voice.system_mute = false;
    {   // A headset the PS5 holds: listed last, picking it explains and sends nothing.
        s.prefs.usb_headset = 3;
        s.voice.usb_devices = {{0x0951, 0x16c4, "HyperX", true, true, true, false, "USB headset is Off"}};
        room.open("call");
        move(hui::Direction::right); move(hui::Direction::right);
        press(hui::Action::confirm); move(hui::Direction::down); press(hui::Action::confirm);
        const auto list = discord::call_devices(s, false);
        for (int i = discord::call_device_selected(s, false, list); i + 1 < static_cast<int>(list.size()); ++i) move(hui::Direction::down);
        requests.clear();
        assert(press(hui::Action::confirm) && requests.empty() && !list.back().selectable);
        s.prefs.usb_headset = 0;
        s.voice.usb_devices.clear();
    }
    for (bool input_device : {false, true}) {
        auto open_list = [&] {
            room.open("call");
            move(hui::Direction::right); move(hui::Direction::right);
            press(hui::Action::confirm);
            if (!input_device) move(hui::Direction::down);
            press(hui::Action::confirm);
        };
        s.prefs.overlay = false;
        s.prefs.speaker = s.prefs.microphone = 0;
        s.prefs.audio_out_device = s.prefs.audio_in_device = -1; // follow the older keys again
        requests.clear();
        open_list();
        press(hui::Action::confirm); // Automatic saves without a dialog.
        assert(!requests.empty());
        for (const auto& request : requests) assert(request.kind == discord::Request::Kind::set_pref && request.value == 0);
        assert(requests.back().content == (input_device ? "audio_in_device" : "audio_out_device"));
        requests.clear();
        open_list(); move(hui::Direction::down);
        press(hui::Action::confirm); // TV opens the dialog; no preference request.
        assert(requests.empty());
        press(hui::Action::back); // Ignore.
        assert(requests.empty() && s.prefs.speaker == 0 && s.prefs.microphone == 0);
        assert(press(hui::Action::back)); // Audio panel remains open.
        assert(!press(hui::Action::back));
        open_list(); move(hui::Direction::down);
        press(hui::Action::confirm); press(hui::Action::confirm);
        assert(requests.size() >= 2 && requests[0].kind == discord::Request::Kind::relay_pick);
        assert(requests[0].content == (input_device ? "input" : "output"));
        // then the exact port picked (TV / console, Controller mic), last
        assert(requests.back().kind == discord::Request::Kind::set_pref);
        assert(requests.back().content == (input_device ? "audio_in_device" : "audio_out_device"));
        assert(requests.back().value == (input_device ? int{AUDIO_IN_CONTROLLER} : int{AUDIO_OUT_TV}));
        assert(s.prefs.speaker == 0 && s.prefs.microphone == 0);
        requests.clear();
        s.overlay_pick = {s.overlay_pick.seq + 1, input_device ? "input" : "output", "pending"};
        s.prefs.overlay = true;
        open_list(); move(hui::Direction::down); press(hui::Action::confirm);
        assert(requests.empty()); // No source edits while core holds the pick.
        s.overlay_pick.result = "failed";
        hui::InputFrame idle;
        room.update(s, idle, 0.1f, feedback, requests);
        assert(s.prefs.speaker == 0 && s.prefs.microphone == 0);
        open_list(); move(hui::Direction::down); press(hui::Action::confirm);
        assert(!requests.empty() && requests[0].kind == discord::Request::Kind::set_pref);
        assert(requests[0].content == (input_device ? "microphone" : "speaker") && requests[0].value == 1);
        assert(requests.back().content == (input_device ? "audio_in_device" : "audio_out_device"));
    }
    puts("Call audio: Call output/Call input lists, device prefs, panel/list back, input/output requests, USB ordering, hot unplug, reopen, relay dialog/ignore/directions/pending guard passed");
}
