#include <cstring>
// SPDX-License-Identifier: AGPL-3.0-or-later
// Exercise shipped Settings input, row/picker builders, and dropdowns without a renderer or PS5 SDK.
#include "../app/src/screens/settings.cpp"
#include "../app/src/discord/audio_devices.hpp"
#include <cassert>
#include <cmath>
#include <cstdio>

int main()
{
    // A request target is short-lived, never inferred from focus or a connected address.
    {
        discord::Bluetooth b;
        const discord::Bluetooth::Device old_device{"old", "Old headset", true};
        const discord::Bluetooth::Device new_device{"new", "New headset", false};
        b.state = "connecting";
        assert(screens::bt_pending_valid(b, "old", 1.0f, 20.0f));
        assert(!screens::bt_pending_valid(b, "old", 20.0f, 20.0f));
        assert(!screens::bt_pending_valid(b, "", 1.0f, 20.0f));
        assert(screens::bt_row_connecting(b, old_device, "old"));
        assert(!screens::bt_row_connecting(b, new_device, "old"));
        b.addr = "new";
        assert(!screens::bt_pending_valid(b, "old", 1.0f, 20.0f));
        assert(!screens::bt_row_connecting(b, old_device, "old"));
        b.addr.clear();
        for (const char *state : {"off", "idle", "connected"}) {
            b.state = state;
            assert(!screens::bt_pending_valid(b, "old", 1.0f, 20.0f));
            assert(!screens::bt_row_connecting(b, old_device, "old"));
        }
        b.state = "scanning";
        assert(screens::bt_pending_valid(b, "old", 1.0f, 20.0f));
        assert(!screens::bt_row_connecting(b, old_device, "old"));
        b.state = "connecting";
        assert(!screens::bt_row_connecting(b, old_device, "")); // later auto-connect has no old target
        b.connecting_addr = "new"; // realistic tour target, with addr/name empty
        assert(screens::bt_row_connecting(b, new_device, ""));
        assert(!screens::bt_row_connecting(b, old_device, "old"));
    }
    // Three words: natural word advances plus stretched gaps fill the pane.
    // Every wrapped line justifies; paragraph ends and one-word lines stay left-aligned.
    {
        const float words = 180.0f, space = 8.0f, width = 212.0f;
        const float measured = words + 2.0f * space;
        const float extra = screens::help_extra_space(measured, width, space, 2, false, true);
        assert(extra > 0.0f);
        assert(std::fabs(words + 2.0f * (space + extra) - width) < 0.001f);
        assert(screens::help_extra_space(measured, width, space, 2, true, true) == 0.0f);
        assert(screens::help_extra_space(measured, width, space, 2, false, false) == 0.0f);
        assert(screens::help_extra_space(80.0f, width, space, 0, false, true) == 0.0f);
        assert(screens::help_extra_space(100.0f, width, space, 1, false, true) == 112.0f);
        assert(screens::help_extra_space(240.0f, width, space, 1, false, true) == 0.0f);
        assert(screens::help_extra_space(100.0f, 113.0f, space, 1, false, true) == 13.0f); // no gap cap
    }
    // Exercise the same pending-choice state used by SettingsScreen. Browsing
    // never applies a value: only picked asks the caller to save option.
    {
        using Event = screens::SettingsDropdown::Event;
        screens::SettingsDropdown drop;
        hui::InputFrame input;
        auto nav = [&](hui::Direction direction, int count = 3) {
            input = {};
            input.nav = direction;
            return drop.handle(input, "test_choice", count);
        };
        auto press = [&](hui::Action action, int count = 3) {
            input = {};
            input.pressed = hui::action_bit(action);
            return drop.handle(input, "test_choice", count);
        };
        assert(!drop.open && press(hui::Action::confirm) == Event::none);
        drop.begin("test_choice", 3, 1);
        assert(drop.open && drop.option == 1);
        assert(nav(hui::Direction::down) == Event::moved && drop.option == 2);
        assert(nav(hui::Direction::down) == Event::moved && drop.option == 0);
        assert(nav(hui::Direction::up) == Event::moved && drop.option == 2);
        assert(nav(hui::Direction::left) == Event::none && drop.option == 2 && drop.open);
        assert(nav(hui::Direction::right) == Event::none && drop.option == 2 && drop.open);
        assert(press(hui::Action::back) == Event::closed && !drop.open);
        drop.begin("test_choice", 3, 1); // reopening starts at saved value, discards cancelled highlight
        assert(drop.option == 1);
        assert(nav(hui::Direction::down) == Event::moved);
        assert(press(hui::Action::confirm) == Event::picked && !drop.open && drop.option == 2);
        drop.begin("test_choice", 3, 2);
        assert(press(hui::Action::confirm) == Event::picked && drop.option == 2); // unchanged pick
        drop.begin("test_choice", 20, 19);
        assert(nav(hui::Direction::down, 20) == Event::moved && drop.option == 0);
        for (int i = 1; i < 20; ++i) {
            assert(nav(hui::Direction::down, 20) == Event::moved && drop.option == i);
        }
        assert(press(hui::Action::confirm, 10) == Event::closed && !drop.open); // option count changed
        drop.begin("test_choice", 1, 0);
        assert(nav(hui::Direction::up, 1) == Event::moved && drop.option == 0);
        assert(press(hui::Action::confirm, 0) == Event::closed && !drop.open);
        drop.begin("test_choice", 3, 1);
        drop = {}; // SettingsScreen::open resets pending state
        assert(!drop.open && drop.option == 0);
    }
    {
        using Event = screens::SettingsDropdown::Event;
        screens::SettingsDropdown drop;
        hui::InputFrame cross;
        cross.pressed = hui::action_bit(hui::Action::confirm);
        char key[] = "bt_handsfree";
        drop.begin(key, 2, 1);
        key[0] = 'x'; // owns the identity, does not retain the caller's buffer
        assert(drop.key == "bt_handsfree" && drop.count == 2);
        assert(drop.handle(cross, "usb_headset", 4) == Event::closed && !drop.open);
        drop.begin("bt_handsfree", 2, 1);
        assert(drop.handle(cross, "overlay_open", 2) == Event::closed && !drop.open); // same count, different key
        drop.begin("bt_handsfree", 2, 1);
        assert(drop.handle(cross, nullptr, 0) == Event::closed && !drop.open);
        drop.begin("golive_bitrate", 20, 19);
        assert(drop.handle(cross, "golive_bitrate", 10) == Event::closed && !drop.open);
        drop.begin("bt_handsfree", 2, 1);
        assert(drop.handle(cross, "bt_handsfree", 2) == Event::picked);
        assert(drop.key == "bt_handsfree" && drop.option == 1);
    }
    // Drive the actual screen state machine with simultaneous pad input and
    // live snapshot changes. No draw path, fonts, or renderer is needed.
    {
        using hui::Action;
        using hui::Direction;
        hui::ui::Fonts fonts;
        hui::app::ArtSet art;
        screens::Ink ink{fonts, art};
        screens::SettingsScreen screen(ink);
        discord::Snapshot snapshot;
        hui::Settings settings;
        hui::ui::Feedback feedback;
        std::vector<discord::Request> requests;
        bool changed = false;
        auto step = [&](Direction nav = Direction::none, std::uint32_t pressed = 0) {
            hui::InputFrame input;
            input.nav = nav;
            input.pressed = pressed;
            feedback.clear();
            requests.clear();
            assert(screen.update(snapshot, input, 0.0f, feedback, requests, settings, changed));
            assert(!changed);
        };
        auto cross = [&] { step(Direction::none, hui::action_bit(Action::confirm)); };
        auto back = [&] { step(Direction::none, hui::action_bit(Action::back)); };
        auto has_cue = [&](hui::audio::Cue cue) {
            return std::any_of(feedback.cues.begin(), feedback.cues.end(),
                               [&](const auto &event) { return event.cue == cue; });
        };
        auto headsets = [&](bool manual) {
            screen.open();
            snapshot.prefs.usb_headset = manual ? 2 : 0;
            snapshot.bt.state = "ready";
            snapshot.bt.on = snapshot.bt.enabled = true;
            step(Direction::down); // Voice
            step(Direction::down); // Headsets
            step(Direction::right); // USB headset
            for (int i = 0; i < (manual ? 4 : 3); ++i) step(Direction::down);
            cross(); // Bluetooth call mode
            assert(has_cue(hui::audio::Cue::modal_open) && requests.empty());
        };
        for (bool manual : {false, true}) {
            headsets(manual);
            snapshot.bt.on = false; // opening row disappears beyond the new list's end
            cross();
            assert(requests.empty() && has_cue(hui::audio::Cue::modal_close));
            cross(); // repaired focus opens USB headset, does not pick a stale option
            assert(requests.empty() && has_cue(hui::audio::Cue::modal_open));
            back();
        }
        headsets(true);
        snapshot.prefs.usb_headset = 0; // Manual device row disappears; call mode moves 4 -> 3
        cross();
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_close));
        headsets(false);
        snapshot.prefs.usb_headset = 2; // old index 3 becomes Bluetooth headset (not a choice)
        cross();
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_close));
        headsets(false);
        step(Direction::down, hui::action_bit(Action::confirm)); // dropdown navigation wins over Cross
        assert(requests.empty());
        cross();
        assert(requests.size() == 1 && requests[0].content == "bt_handsfree" && requests[0].value == 1);

        screen.open();
        snapshot.prefs.golive_quality = 0;
        snapshot.prefs.golive_bitrate = 3;
        // Section Down+Cross must only move, then a fresh Cross enters Voice.
        step(Direction::down, hui::action_bit(Action::confirm));
        cross();
        for (int i = 0; i < 5; ++i) step(Direction::down); // past the devices, Refresh and the microphone test
        step(Direction::right); // microphone gain slider, proving row focus was not entered early
        assert(requests.size() == 1 && requests[0].content == "mic_gain");
        back();
        step(Direction::down); // Headsets
        step(Direction::down); // Go Live
        step(Direction::right);
        step(Direction::down, hui::action_bit(Action::confirm)); // only move quality -> bitrate
        assert(requests.empty() && !has_cue(hui::audio::Cue::modal_open));
        cross(); // starts at bitrate 3, not old quality 0
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_open));
        cross(); // same option -> no request
        assert(requests.empty());
        step(Direction::up); // quality
        step(Direction::right, hui::action_bit(Action::confirm)); // quality warning only
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_open));
        cross(); // must reach warning, not a simultaneously opened dropdown
        assert(requests.size() == 1 && requests[0].content == "golive_quality" && requests[0].value == 1);
        cross(); // a new Cross opens choices only after warning is gone
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_open));
        back();
        step(Direction::down); // bitrate
        step(Direction::right, hui::action_bit(Action::confirm));
        assert(requests.size() == 1 && requests[0].content == "golive_bitrate" && requests[0].value == 4);
        assert(!has_cue(hui::audio::Cue::modal_open));
        // A count change with the same key cancels before Cross can save.
        snapshot.prefs.golive_quality = 2;
        snapshot.prefs.golive_bitrate = 19;
        cross();
        assert(has_cue(hui::audio::Cue::modal_open));
        snapshot.prefs.golive_quality = 0;
        cross();
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_close));

        // Call output and Call input through the real screen: TV speakers + controller mic.
        auto sent = [&](std::initializer_list<std::pair<const char *, int>> want) {
            if (requests.size() != want.size()) return false;
            std::size_t i = 0;
            for (const auto &[key, value] : want)
                if (requests[i].kind != discord::Request::Kind::set_pref || requests[i].content != key ||
                    requests[i++].value != value) return false;
            return true;
        };
        auto apply = [&] { for (const auto &r : std::vector<discord::Request>(requests)) snapshot.prefs.set(r.content, r.value); };
        screen.open();
        snapshot.prefs.speaker = snapshot.prefs.microphone = 0;
        snapshot.prefs.discord_audio_target = 1; // an older "Discord audio: Controller"
        step(Direction::down); // Voice
        step(Direction::right); // Call output (Automatic)
        step(Direction::right); // -> TV / console speakers
        assert(sent({{"speaker", 1}, {"discord_audio_target", 0}, {"audio_out_device", AUDIO_OUT_TV}}));
        apply();
        assert(discord::call_out_device(snapshot.prefs) == AUDIO_OUT_TV);
        step(Direction::down); // Call input
        cross(); // the list opens on Automatic
        assert(requests.empty() && has_cue(hui::audio::Cue::modal_open));
        step(Direction::down); // Controller mic
        cross();
        assert(sent({{"microphone", 1}, {"audio_in_device", AUDIO_IN_CONTROLLER}}));
        apply();
        assert(discord::call_in_device(snapshot.prefs) == AUDIO_IN_CONTROLLER &&
               discord::call_out_device(snapshot.prefs) == AUDIO_OUT_TV); // independent
        step(Direction::up); // Call output, on TV
        step(Direction::left); // back to Automatic: an explicit Automatic plays on the console
        assert(sent({{"speaker", 0}, {"discord_audio_target", 0}, {"audio_out_device", AUDIO_OUT_AUTO}}));
        apply();
        cross(); // the controller's own speaker, from the list
        step(Direction::down); step(Direction::down); step(Direction::down);
        cross();
        assert(sent({{"speaker", 1}, {"discord_audio_target", 1}, {"audio_out_device", AUDIO_OUT_PAD_SPEAKER}}));
        assert(discord::call_in_device(snapshot.prefs) == AUDIO_IN_CONTROLLER); // input untouched
    }
    // Device lists: real names, saved/unplugged USB, Bluetooth, active device, compatibility.
    {
        discord::Snapshot s;
        auto names = [](const std::vector<discord::CallDevice> &d) { std::string all; for (const auto &x : d) all += x.name + "|"; return all; };
        assert(names(discord::call_devices(s, false)) ==
               "Automatic|Console default (PS5 Settings)|Controller (headphones or speaker)|Controller speaker only|");
        assert(names(discord::call_devices(s, true)) == "Automatic|Console microphone (PS5 Settings)|");
        // Older prefs map onto the devices (no audio_*_device from an older core).
        s.prefs.speaker = 1; s.prefs.discord_audio_target = 1; s.prefs.microphone = 1;
        assert(discord::call_device_selected(s, false, discord::call_devices(s, false)) == 2);
        assert(discord::call_device_selected(s, true, discord::call_devices(s, true)) == 1);
        s.prefs.speaker = 2; s.prefs.discord_audio_target = 0; // parked USB controller reads as TV
        assert(discord::call_out_device(s.prefs) == AUDIO_OUT_TV);
        // A USB headset with play + record, and a Bluetooth headset with a working mic.
        s.voice.usb_devices.push_back({0x046d, 0x0a8f, "Desk headset", true, true, false, false, "", false, false});
        s.voice.usb_devices.push_back({0x1234, 0x0001, "", true, false, false, false, "", false, false});
        s.bt.name = "Buds"; s.bt.mic = "ok";
        assert(names(discord::call_devices(s, false)) == "Automatic|Console default (PS5 Settings)|Controller (headphones or speaker)|"
                                                       "Controller speaker only|Buds|Desk headset|USB audio 1234:0001|");
        assert(names(discord::call_devices(s, true)) == "Automatic|Console microphone (PS5 Settings)|Buds mic|Desk headset mic|");
        s.bt.mic = "failed"; // the headset mic did not start: not offered as an input
        assert(names(discord::call_devices(s, true)) == "Automatic|Console microphone (PS5 Settings)|Desk headset mic|");
        // USB headset mic + TV speakers: the pick sends the USB id, the older key, then the device.
        const auto in = discord::call_devices(s, true);
        const auto picks = discord::call_device_prefs(true, in[2]);
        assert(picks.size() == 4 && !std::strcmp(picks[0].first, "usb_in_vid") && picks[0].second == 0x046d &&
               !std::strcmp(picks[2].first, "microphone") && picks[2].second == 4 &&
               !std::strcmp(picks[3].first, "audio_in_device") && picks[3].second == AUDIO_IN_USB);
        for (const auto &[k, v] : picks) s.prefs.set(k, v);
        assert(discord::call_device_selected(s, true, discord::call_devices(s, true)) == 2);
        // Unplugged: still listed and selected, marked not connected.
        s.voice.usb_devices.clear();
        const auto gone = discord::call_devices(s, true);
        assert(gone.back().name == "USB audio 046d:0a8f (not connected)" && !gone.back().connected);
        assert(discord::call_device_selected(s, true, gone) == static_cast<int>(gone.size()) - 1);
        // Bluetooth chosen but not connected: Automatic is shown selected (the core falls back too).
        s.prefs.speaker = 3; s.bt.name.clear();
        assert(discord::call_device_selected(s, false, discord::call_devices(s, false)) == 0);
        // In a call, Automatic names the device in use; the row says what the call is using.
        s.prefs.speaker = 0; s.prefs.discord_audio_target = 0;
        s.voice.state = discord::VoiceState::connected;
        s.voice.speaker.effective = "app";
        assert(discord::call_devices(s, false)[0].name == "Automatic (Console default (PS5 Settings))");
        s.prefs.speaker = 1; s.prefs.discord_audio_target = 1;
        assert(discord::call_device_active(s, false) == "Controller (headphones or speaker)");
        s.voice.microphone.effective = "app";
        assert(discord::call_device_active(s, true) == "Console microphone (PS5 Settings)");
        hui::Settings app;
        const auto rows = screens::rows_for(1, s, app, "test");
        assert(rows[0].desc == "In this call: Controller (headphones or speaker)\nNo USB headset connected" &&
               rows[1].desc == "In this call: Console microphone (PS5 Settings)\nNot connected: the call uses Automatic until it is back");
        // The new pref, when the model has it, wins over the older keys; unknown ids read Automatic.
        [](auto prefs) { // generic: the branch for a model without the fields is never instantiated
            if constexpr (requires { prefs.audio_out_device; prefs.audio_in_device; }) {
                prefs.audio_out_device = AUDIO_OUT_PAD_SPEAKER;
                assert(discord::call_out_device(prefs) == AUDIO_OUT_PAD_SPEAKER);
                prefs.audio_out_device = -1; // an older core: derived from speaker 1 + target 1
                assert(discord::call_out_device(prefs) == AUDIO_OUT_CONTROLLER);
                prefs.audio_out_device = 99; // a newer core's unknown id
                assert(discord::call_out_device(prefs) == AUDIO_OUT_AUTO);
                prefs.audio_in_device = 42;
                assert(discord::call_in_device(prefs) == AUDIO_IN_AUTO);
                puts("call devices: model has audio_out_device/audio_in_device (patched model): explicit, -1, unknown ids");
            } else {
                puts("call devices: model without audio_*_device: derived from speaker/microphone/discord_audio_target");
            }
        }(s.prefs);
        puts("call devices: lists, names, selection, unplugged USB, Bluetooth mic, active device, picks passed");
    }
    // Screen-space placement accounts for the row viewport's scroll transform.
    // Long bitrate menus expose every option through a bounded visible window.
    for (int count : {2, 3, 4, 13, 20}) {
        for (float y : {282.0f, 498.0f, 714.0f, 870.0f}) {
            const hui::gfx::Rect anchor{224.0f, y, 1176.0f, 96.0f};
            for (int option = 0; option < count; ++option) {
                const auto drop = screens::dropdown_layout(anchor, count, option);
                assert(drop.rect.y >= screens::kRowY);
                assert(drop.rect.y + drop.rect.h <= screens::kPanelY + screens::kPanelH - 16);
                assert(drop.rect.x >= anchor.x && drop.rect.x + drop.rect.w <= anchor.x + anchor.w);
                assert(drop.visible > 0 && drop.visible <= count && drop.visible <= 8);
                assert(drop.first >= 0 && drop.first + drop.visible <= count);
                assert(option >= drop.first && option < drop.first + drop.visible);
                if (y == 282.0f) assert(drop.rect.y > anchor.y + anchor.h);
                if (y == 870.0f) assert(drop.rect.y + drop.rect.h < anchor.y);
            }
        }
    }
    discord::Snapshot s;
    hui::Settings app;
    assert(s.prefs.overlay && s.prefs.overlay_open == 0 && s.prefs.overlay_combo == 0);
    s.prefs.set("overlay_combo", 1088);assert(s.prefs.overlay_combo == 1088);
    s.overlay_state = "running"; // the Overlay page lists its rows only for a build with an overlay
    for (int mode : {0, 1}) {
        s.prefs.set("overlay_open", mode);
        bool found_open = false, found_hold = false;
        for (const auto &row : screens::rows_for(4, s, app, "test")) {
            if (row.key && !std::strcmp(row.key, "overlay_open")) {
                found_open = true;
                assert(row.title == "Overlay button" && row.level == mode);
                assert(row.value == (mode ? "Circle + L1" : "Hold Options"));
                assert(row.desc.empty());
            }
            if (row.key && !std::strcmp(row.key, "overlay_hold")) {
                found_hold = true;assert(row.title == "Button hold time");
            }
        }
        assert(found_open && found_hold);
    }
    assert(setting_help_text(nullptr) == nullptr);
    assert(setting_help_text("missing") == nullptr);
    assert(setting_help_text("mic_gain") == setting_help_entry("mic_gain")->text); // every row id resolves (below)
    assert(!std::strcmp(setting_help_entry("mic_gain")->title, "Microphone volume"));
    const char *sections[] = {"Account", "Voice", "Headsets", "Go Live", "Overlay", "Notifications",
                              "Sounds and controls", "Privacy", "About"};
    for (int i=0;i<screens::kSectionCount;++i) assert(!std::strcmp(screens::kSections[i].name,sections[i]));
    const auto preview = screens::settings_layout(false), focused = screens::settings_layout(true);
    assert(focused.section_width == 96 && focused.row_width > preview.row_width);
    auto voice_rows = screens::rows_for(1, s, app, "test");
    const char *voice[] = {"Call output", "Call input", "USB audio", "Refresh audio devices", "Test microphone", "Microphone volume", "Microphone sensitivity", "Call volume",
                          "Headset volume", "Game sound during calls", "Mute TV when using a headset"};
    assert(voice_rows.size()==14);
    // Known limits closes the section: a fact row whose help pane carries the disclaimer.
    {
        const auto &limits = voice_rows[13];
        assert(limits.kind==screens::Kind::value && limits.act==screens::Act::none);
        assert(limits.title=="Known limits" && !limits.key && limits.desc.empty() && screens::focusable(limits));
        const SettingHelp *h = setting_help_entry(limits.help_id);
        assert(h && !std::strcmp(limits.help_id,"audio_limits") && !std::strcmp(h->title,"Known limits"));
        for (const char *must : {"PS5 Settings > Sound", "cannot pick USB or HDMI", "experimental", "disconnected",
                                 "Leave USB headset Off", "Go Live", "TV is muted", "mutes the console microphone",
                                 "Not every setup has been tested"})
            assert(std::strstr(h->text, must));
        assert(std::strstr(screens::kSections[1].about, "Known limits"));
        assert(std::strstr(setting_help_text("usb_headset"), "experimental"));
        // The help pane is about 370 px wide at 25 px: under 20 lines of about 28 characters fits above the hints.
        assert(std::strlen(h->text) < 560);
    }
    // The one video switch closes the Voice section and keeps its description (src/video_policy.h).
    assert(voice_rows[11].title=="Video feeds" && !std::strcmp(voice_rows[11].key,"video_mode"));
    assert(voice_rows[11].kind==screens::Kind::choice && voice_rows[11].count==3 && voice_rows[11].value=="Thumbnails only");
    assert(voice_rows[11].desc.rfind("Off: no video at all.",0)==0 && voice_rows[11].help_id==voice_rows[11].key);
    s.prefs.video_mode=2;
    assert(screens::rows_for(1,s,app,"test")[11].value=="Full");
    s.prefs.video_mode=0;
    assert(screens::rows_for(1,s,app,"test")[11].value=="Off");
    s.prefs.video_mode=1;
    // Hardware video decoding (feature/hwdecode-live): a toggle after Video feeds, on by default (1),
    // on for 2 as well; its help says software takes over by itself.
    {
        const auto &hw = voice_rows[12];
        assert(hw.title=="Hardware video decoding" && !std::strcmp(hw.key,"video_hwdec") && hw.kind==screens::Kind::toggle);
        assert(hw.on && hw.act==screens::Act::pref && hw.desc.empty() && hw.help_id==hw.key);
        const SettingHelp *h = setting_help_entry("video_hwdec");
        assert(h && std::strstr(h->text, "software decoding by itself") && std::strlen(h->text) < 560);
        s.prefs.video_hwdec=0;
        assert(!screens::rows_for(1,s,app,"test")[12].on);
        s.prefs.video_hwdec=2;
        assert(screens::rows_for(1,s,app,"test")[12].on);
        s.prefs.video_hwdec=1;
    }
    // Call output / Call input: real device names, Automatic first, one pick sends the device.
    {
        auto out_row = voice_rows[0], in_row = voice_rows[1];
        assert(!std::strcmp(out_row.key, "audio_out_device") && !std::strcmp(in_row.key, "audio_in_device"));
        assert(out_row.kind == screens::Kind::choice && out_row.count == 4 && out_row.value == "Automatic");
        assert(!std::strcmp(out_row.options[1], "Console default (PS5 Settings)"));
        assert(!std::strcmp(out_row.options[2], "Controller (headphones or speaker)"));
        assert(!std::strcmp(out_row.options[3], "Controller speaker only"));
        assert(in_row.count == 2 && !std::strcmp(in_row.options[1], "Console microphone (PS5 Settings)") && in_row.value == "Automatic");
        assert(setting_help_entry("audio_out_device") && setting_help_entry("audio_in_device"));
    }
    for (unsigned i=0;i<11;++i) {
        assert(voice_rows[i].title==voice[i] && voice_rows[i].desc.empty()==(i>2)); // the first three: live status
        assert(setting_help_entry(voice_rows[i].help_id) && (!voice_rows[i].key || voice_rows[i].help_id==voice_rows[i].key));
    }
    assert(screens::focusable(screens::rows_for(7,s,app,"test")[1])); // info rows have help too.
    s.prefs.overlay_open=1;s.prefs.overlay_combo=0;
    assert(screens::rows_for(4,s,app,"test")[1].value=="Not set");
    s.prefs.overlay_combo=0xc00;
    assert(screens::rows_for(4,s,app,"test")[1].value=="L1 + R1");
    assert(screens::rows_for(4,s,app,"test")[0].desc=="Loaded and ready");
    const char *overlay_keys[] = {"overlay", "overlay_open", "overlay_hold", "overlay_glance",
                                  "overlay_card_corner", "overlay_pill_corner", "overlay_autoload"};
    auto overlay_rows=screens::rows_for(4,s,app,"test");
    assert(overlay_rows.size()==8 && !std::strcmp(overlay_rows.back().help_id,"reload_overlay"));
    for(unsigned i=0;i<7;++i) assert(!std::strcmp(overlay_rows[i].key,overlay_keys[i]));
    s.prefs.overlay=false;
    assert(screens::rows_for(4,s,app,"test").size()==8);
    s.prefs.overlay=true;
    s.bt.state="ready";s.bt.enabled=true;s.bt.on=false;
    auto headsets=screens::rows_for(2,s,app,"test");
    assert(headsets.size()==2 && headsets.back().title=="Bluetooth");
    s.bt.on=true;s.bt.adapter="USB adapter";s.bt.name="AirPods";s.bt.route="airpods";
    headsets=screens::rows_for(2,s,app,"test");
    assert(headsets.size()==4 && headsets[1].desc=="USB adapter");
    assert(headsets[2].title=="Bluetooth headset" && headsets[2].desc=="Sound and mic in high quality");
    assert(headsets[3].title=="Bluetooth call mode");
    s.bt={};
    s.prefs.golive_method = 1;
    for (const auto &row : screens::rows_for(3, s, app, "test"))
        assert((!row.key || std::strcmp(row.key, "golive_method")) && row.title != "Pairing");
    s.prefs.speaker = s.prefs.microphone = 2;
    for (bool input : {false, true}) {
        const auto devices = discord::audio_devices(s, input);
        assert(discord::audio_device_selected(s, input, devices) == 1);
        for (const auto &device : devices) assert(device.choice != 2);
    }
    s.prefs.speaker = 3;
    s.prefs.microphone = 1;
    s.voice.speaker = {3, "bluetooth", false};
    s.voice.microphone = {1, "app", false};
    auto rows = screens::rows_for(2, s, app, "test");
    assert(rows[0].title == "USB headset");
    for (const auto &row : rows) assert(row.title != "Speaker" && row.title != "Microphone");
    for (int mode = 0; mode < 4; mode++) {
        s.prefs.set("usb_headset", mode);
        rows = screens::rows_for(2, s, app, "test");
        assert(rows[0].level == mode && rows[0].value == screens::kUsbModes[mode]);
        assert(rows.size() == (mode == 2 ? 3u : 2u));
        assert(rows.back().title == "Bluetooth");
        for (const auto &row : rows) assert(!row.key || std::strcmp(row.key, "controller_audio"));
        if (mode == 2) assert(rows[1].title == "USB headset device" && rows[1].value == "None");
    }
    s.prefs.set("usb_headset", 2);
    s.prefs.set("usb_headset_vid", 0x1234);
    s.prefs.set("usb_headset_pid", 0x5678);
    rows = screens::rows_for(2, s, app, "test");
    assert(rows[1].value == "USB audio 1234:5678" && rows[1].desc == "Not connected");
    auto choices = screens::usb_choices(s);
    assert(choices.size() == 1 && choices[0].vid == 0x1234 && choices[0].pid == 0x5678);
    s.voice.usb_devices.push_back({0x1234, 0x5678, "Desk headset", true, true, true, false,
                                 "PS5 is using it; taken during calls"});
    choices = screens::usb_choices(s);
    assert(choices.size() == 1); // Connected saved device appears once, even when PS5-owned.
    rows = screens::rows_for(2, s, app, "test");
    assert(rows[1].value == "Desk headset" && rows[1].desc == "PS5 is using it; taken during calls");
    s.voice.usb_devices[0].reason = "Replug to use again";
    rows = screens::rows_for(2, s, app, "test");
    assert(rows[1].desc == "Replug to use again");
    s.voice.usb_devices[0].ps5 = false;
    s.voice.usb_devices[0].active = true;
    s.voice.usb_devices[0].reason.clear();
    rows = screens::rows_for(2, s, app, "test");
    assert(rows[1].desc == "In use");
    s.prefs.set("usb_out_vid", 0x1234);
    s.prefs.set("usb_out_pid", 0x5678);
    s.prefs.set("speaker", 4);
    s.prefs.set("microphone", 3);
    assert(s.prefs.speaker == 4 && s.prefs.microphone == 3);
    auto input = discord::audio_devices(s, true), output = discord::audio_devices(s, false);
    assert(input.size() == 3 && output.size() == 3);
    assert(input[0].name == "Automatic" /* microphone 3 picked */ && output[1].name == "TV / Controller");
    assert(input[1].name == "TV / Controller" && input[1].choice == 1);
    assert(input[2].name == "Desk headset" && input[2].choice == 4);
    s.bt.name = "AirPods Pro";
    s.bt.mic = "off"; // Available mic can start when selected.
    s.voice.controller_available = true;
    s.voice.usb_devices.push_back({1, 2, "USB mic", false, true, false, false, ""});
    s.voice.usb_devices.push_back({3, 4, "USB DAC", true, false, false, false, ""});
    input = discord::audio_devices(s, true); output = discord::audio_devices(s, false);
    assert(input.size() == 5 && output.size() == 5);
    assert(input[2].name == "AirPods Pro" && input[3].name == "Desk headset");
    assert(input.back().name == "USB mic" && output.back().name == "USB DAC");
    assert(discord::audio_device_selected(s, true, input) == 2);
    assert(discord::audio_device_selected(s, false, output) == 3);
    s.bt.mic = "failed";
    input = discord::audio_devices(s, true);
    assert(input[2].name == "Desk headset" && discord::audio_device_selected(s, true, input) == 0);
    s.prefs.microphone = 4;
    s.prefs.set("usb_out_vid", 3); s.prefs.set("usb_out_pid", 4);
    s.prefs.set("usb_in_vid", 1); s.prefs.set("usb_in_pid", 2);
    assert(discord::audio_device_selected(s, true, input) == 3);
    assert(discord::audio_device_selected(s, false, output) == 4);
    assert(s.prefs.usb_headset_vid == 0x1234 && s.prefs.usb_headset_pid == 0x5678);
    s.prefs.microphone = 1;
    assert(discord::audio_device_selected(s, true, input) == 1 && input[1].name == "TV / Controller");
    for (int mode = 0; mode < 4; ++mode) {
        s.prefs.usb_headset = mode;
        s.voice.usb_devices[0].ps5 = true;
        for (bool recording : {false, true}) {
            const auto devices = discord::audio_devices(s, recording);
            bool found = false;
            for (const auto &device : devices) found |= device.name == "Desk headset";
            assert(found == (mode == 1 || mode == 2));
            if (mode == 3)
                for (const auto &device : devices) assert(device.choice != 4);
        }
    }
    s.voice.controller_available = false;
    s.bt.name.clear(); s.voice.usb_devices.clear();
    input = discord::audio_devices(s, true); output = discord::audio_devices(s, false);
    assert(input.size() == 2 && output.size() == 2);
    assert(discord::audio_device_selected(s, false, output) == 0);
    // Automatic remains choice 0, but names the effective route independently per direction.
    s.prefs.speaker = s.prefs.microphone = 0;
    s.voice.speaker.effective = "usb_headset";
    s.voice.microphone.effective = "bluetooth";
    s.bt.name = "AirPods Pro";
    s.voice.usb_devices = {{1, 2, "Desk mic", false, true, false, true, "", false, true},
                           {3, 4, "ddHiFi DAC", true, false, false, true, "", true, false}};
    output = discord::audio_devices(s, false); input = discord::audio_devices(s, true);
    assert(output[0].choice == 0 && output[0].name == "Automatic (ddHiFi DAC)");
    assert(input[0].name == "Automatic (AirPods Pro)");
    assert(discord::audio_device_selected(s, false, output) == 0);
    s.voice.microphone.effective = "usb_headset";
    assert(discord::audio_devices(s, true)[0].name == "Automatic (Desk mic)");
    s.voice.speaker.effective = "remote_play";
    assert(discord::audio_devices(s, false)[0].name == "Automatic (TV / Controller)");
    s.prefs.speaker = 1; // a device picked: Automatic names nothing (it would route elsewhere)
    assert(discord::audio_devices(s, false)[0].name == "Automatic");
    s.prefs.speaker = 0;
    s.voice.speaker.effective.clear();
    assert(discord::audio_devices(s, false)[0].name == "Automatic");
    s.voice.speaker.effective = "usb_headset";
    s.voice.usb_devices[1].active_out = false;
    assert(discord::audio_devices(s, false)[0].name == "Automatic");
    s.voice.speaker.effective = "bluetooth";
    s.bt.name = std::string(26, 'x') + "é long"; // UTF-8 crosses the device-name limit.
    const auto label = discord::audio_devices(s, false)[0].name;
    assert(label == "Automatic (" + std::string(26, 'x') + ")" && label.size() < 40);
    puts("Audio settings: dropdown identity/count invalidation, simultaneous input priority, pending/pick/cancel/wrap and placement, route choices/fallbacks, dynamic call devices, USB direction fallback, four USB modes, Manual saved/disconnected/PS5-owned devices passed");
}
