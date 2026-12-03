// SPDX-License-Identifier: AGPL-3.0-or-later
// Settings > Voice, the USB audio rows and "Test microphone", through the shipped screen, the shipped
// capture gate (discord/mic_test.hpp, held by platform/ps5/voice_audio) and the device list.
#include <cstring>
#include "../app/src/screens/settings.cpp"
#undef NDEBUG
#include <cassert>
#include <cstdio>

using discord::MicCapture;
using discord::MicGate;
using discord::MicLevel;
using discord::MicTest;
using State = discord::MicTest::State;

static void gate()
{
    MicGate g;
    assert(!g.wanted() && !g.publish() && g.take().capture == MicCapture::off);
    // The test opens the capture and publishes nothing.
    assert(g.ask_test(0, true) && g.wanted() && !g.publish() && g.take().capture == MicCapture::opening);
    g.opened();
    g.grain(400.0f);
    g.grain(90.0f);
    MicLevel l = g.take();
    assert(l.capture == MicCapture::open && l.rms == 400.0f && l.grains == 2);
    assert(g.take().rms == 0.0f); // the loudest since the last frame, once
    // A call takes the capture: the test is over, and refused for as long as the call is there.
    g.set_call(true, true);
    assert(!g.testing() && g.publish() && !g.ask_test(1, true) && g.take().capture == MicCapture::busy);
    g.set_call(true, false); // muted in the call: still the call's, and the test must not open it
    assert(!g.ask_test(2, true) && !g.wanted());
    g.set_call(false, false);
    assert(!g.wanted() && g.ask_test(3, true));
    // A voice message: the same.
    g.set_recording(true);
    assert(!g.testing() && g.wanted() && !g.publish() && !g.ask_test(4, true) && g.take().capture == MicCapture::busy);
    g.set_recording(false);
    // Released: exactly the state before the test.
    assert(g.ask_test(5, true));
    g.stop_test();
    assert(!g.wanted() && !g.publish() && g.take().capture == MicCapture::off);
    g.set_call(true, true);
    assert(g.publish()); // a call after a test is heard as ever
    g.set_call(false, false);
    // The panel stopped asking (an incoming call's card): closed within half a second.
    assert(g.ask_test(10, true));
    g.tick(10 + MicGate::kTestLeaseUs, true);
    assert(g.testing());
    g.tick(11 + MicGate::kTestLeaseUs, true);
    assert(!g.wanted());
    // Behind a game or the quick menu.
    assert(g.ask_test(20, true));
    g.tick(21, false);
    assert(!g.wanted() && g.take().capture == MicCapture::hidden && !g.ask_test(22, false));
    // The PS5 refuses the microphone.
    assert(g.ask_test(30, true));
    g.failed(static_cast<int>(0x80260005u));
    l = g.take();
    assert(l.capture == MicCapture::failed && l.error == static_cast<int>(0x80260005u));
    puts("mic gate: open, never published, call/muted call/voice message refuse it, released, lease, behind, failure passed");
}

static void machine()
{
    MicTest t;
    MicLevel l;
    auto run = [&](float seconds, float rms, bool in_call = false) {
        for (float at = 0.0f; at < seconds; at += 0.016f)
        {
            l.rms = rms;
            ++l.grains;
            t.update(0.016f, l, in_call, 5, 5);
        }
    };
    assert(t.state() == State::idle && !t.running());
    assert(!t.start(true) && !t.running() && t.status() == "Not available during a call: the call has the microphone.");
    assert(t.start(false) && t.state() == State::capturing && t.status() == "Opening the microphone...");
    l.capture = MicCapture::open;
    run(0.1f, 30.0f);
    assert(t.state() == State::capturing && t.status() == "Listening. Say something");
    run(0.1f, 2000.0f);
    const float loud = t.bar();
    assert(t.state() == State::detecting && t.status() == "Detecting audio" && loud > 0.3f);
    run(0.1f, 4000.0f);
    assert(t.bar() > loud); // it moves with the voice
    run(0.4f, 30.0f);
    assert(t.state() == State::detecting); // no flicker between words
    run(0.3f, 30.0f);
    assert(t.state() == State::capturing && t.bar() < 0.05f);
    run(2.0f, 30.0f);
    assert(t.state() == State::capturing);
    run(0.5f, 0.0f);
    assert(t.state() == State::silent && t.status() == "Silent - check PS5 Settings > Sound > Microphone" && t.bar() == 0.0f);
    run(0.1f, 2000.0f);
    assert(t.state() == State::detecting);
    t.stop();
    assert(t.state() == State::stopped && !t.running() && t.bar() == 0.0f);
    assert(t.start(false)); // again
    run(0.1f, 2000.0f, true);
    assert(t.state() == State::stopped && t.status() == "Not available during a call: the call has the microphone.");
    assert(t.start(false));
    run(61.0f, 2000.0f);
    assert(t.state() == State::stopped && t.status() == "Test stopped after 60 seconds. The microphone is closed.");
    // Failures say what happened, they never freeze the panel.
    assert(t.start(false));
    l.capture = MicCapture::failed;
    l.error = static_cast<int>(0x80260005u);
    run(0.02f, 0.0f);
    assert(t.state() == State::failed && t.status() == "The PS5 did not open the microphone (error 0x80260005).");
    assert(t.start(false));
    l.capture = MicCapture::opening;
    run(4.1f, 0.0f);
    assert(t.state() == State::failed && t.status() == "The PS5 is not sending any microphone audio.");
    assert(t.start(false)); // open, then the read hangs: the grains stand still
    l.capture = MicCapture::open;
    run(0.1f, 2000.0f);
    for (int i = 0; i < 300; ++i) t.update(0.016f, l, false, 5, 5);
    assert(t.state() == State::failed && t.bar() == 0.0f);
    assert(MicTest::gate(5) == 150.0f && MicTest::gate(10) < 60.0f && MicTest::gate(0) > 450.0f);
    puts("mic test: idle -> capturing -> detecting/silent -> stopped, call refused, time limit, open failure, stalled read passed");
}

static void screen()
{
    using hui::Action;
    using hui::Direction;
    hui::ui::Fonts fonts;
    hui::app::ArtSet art;
    screens::Ink ink{fonts, art};
    screens::SettingsScreen settings(ink);
    discord::Snapshot s;
    hui::Settings app;
    hui::ui::Feedback feedback;
    std::vector<discord::Request> requests;
    bool changed = false;
    MicGate gate;
    std::int64_t now = 0;
    auto count = [&](discord::Request::Kind kind) {
        return std::count_if(requests.begin(), requests.end(), [&](const auto &r) { return r.kind == kind; });
    };
    auto step = [&](Direction nav = Direction::none, std::uint32_t pressed = 0) {
        hui::InputFrame input;
        input.nav = nav;
        input.pressed = pressed;
        requests.clear();
        gate.tick(now, true);
        s.mic_test = gate.take();
        assert(settings.update(s, input, 0.016f, feedback, requests, app, changed));
        for (const auto &r : requests) // as main.cpp's submit
            if (r.kind == discord::Request::Kind::mic_test)
                r.on ? static_cast<void>(gate.ask_test(now, true)) : gate.stop_test();
        now += 16000;
    };
    auto press = [&](Action a) { step(Direction::none, hui::action_bit(a)); };
    constexpr auto kScan = discord::Request::Kind::audio_scan;
    // Entering Voice: exactly one scan, none while it stays, one more on the next visit.
    settings.open();
    step();
    assert(requests.empty() && !settings.audio_shown());
    step(Direction::down);
    assert(count(kScan) == 1 && requests.size() == 1 && settings.audio_shown());
    for (int i = 0; i < 200; ++i)
    {
        step();
        assert(requests.empty());
    }
    step(Direction::down);
    assert(requests.empty() && !settings.audio_shown());
    step(Direction::up);
    assert(count(kScan) == 1);
    // Live: the status line follows the snapshot while the screen stays open.
    auto status = [&] { return screens::rows_for(1, s, app, "t")[2].value; };
    s.voice.usb_scanning = true;
    assert(status() == "Scanning for audio devices...");
    s.voice.usb_scanning = false;
    assert(status() == "No USB headset connected");
    s.prefs.usb_headset = 3;
    s.voice.usb_devices = {{0x0951, 0x16c4, "HyperX Cloud Flight Wireless Headset", true, true, true, false, "USB headset is Off"}};
    assert(status() == "HyperX Cloud Flight Wireless Headset connected - PS5 is using it");
    s.voice.usb_devices.clear();
    assert(status() == "No USB headset connected");
    // Refresh: exactly one scan, no other request.
    step(Direction::right); // Call output
    step(Direction::down);  // Call input
    step(Direction::down);  // USB audio
    press(Action::confirm); // explains, changes nothing
    assert(requests.empty());
    step(Direction::down); // Refresh audio devices
    press(Action::confirm);
    assert(requests.size() == 1 && count(kScan) == 1);
    step();
    assert(requests.empty());
    // Test microphone: only mic_test requests, one a frame, then one that ends it.
    step(Direction::down);
    press(Action::confirm);
    for (int i = 0; i < 100; ++i)
    {
        if (gate.testing()) gate.grain(1500.0f);
        step();
        assert(requests.size() == 1 && requests[0].kind == discord::Request::Kind::mic_test && requests[0].on);
        assert(gate.testing() && !gate.publish());
    }
    press(Action::confirm); // Stop test: the panel stays
    assert(requests.size() == 1 && !requests[0].on && !gate.wanted());
    step();
    assert(requests.empty());
    press(Action::confirm); // Start again, then Circle
    assert(requests.size() == 1 && requests[0].on && gate.testing());
    press(Action::back);
    assert(requests.size() == 1 && !requests[0].on && !gate.wanted());
    step();
    assert(requests.empty());
    // In a call: refused, nothing asked for.
    s.voice.state = discord::VoiceState::connected;
    gate.set_call(true, true);
    press(Action::confirm);
    step();
    assert(requests.empty() && !gate.testing() && gate.publish());
    press(Action::back);
    s.voice.state = discord::VoiceState::idle;
    gate.set_call(false, false);
    // A call that starts during the test takes the microphone.
    press(Action::confirm);
    step();
    assert(gate.testing());
    s.voice.state = discord::VoiceState::connected;
    gate.set_call(true, true);
    step();
    assert(requests.size() == 1 && !requests[0].on && !gate.testing() && gate.publish());
    step();
    assert(requests.empty());
    puts("settings: one scan on entry, one per Refresh, live USB status, microphone test sends only its own request passed");
}

static void rows()
{
    discord::Snapshot s;
    s.overlay_state = "running";
    const discord::UsbAudioDevice hyperx{0x0951, 0x16c4, "HyperX Cloud Flight Wireless Headset", true, true, true, false, ""};
    s.voice.usb_devices = {hyperx};
    for (int mode = 0; mode < 4; ++mode)
        for (bool input : {false, true})
        {
            s.prefs.usb_headset = mode;
            const auto list = discord::call_devices(s, input);
            const auto &d = list.back();
            assert(d.vid == 0x0951 && d.connected); // always listed
            assert(d.selectable == (mode == 1 || mode == 2));
            if (!d.selectable)
            {
                assert(d.status == "HyperX Cloud Flight Wireless Headset connected - PS5 is using it");
                assert(discord::device_held_note(d, input, mode) ==
                       std::string("The PS5 controls this headset. Change the device in PS5 Settings > Sound > ") +
                           (input ? "Microphone." : "Output Device."));
            }
            for (const auto &row : list) // no row without a truth under it, and no false names
                assert(!row.status.empty() && row.name.find("TV /") == std::string::npos && row.name != "Controller mic");
        }
    // A saved pick the PS5 holds: shown as saved, with what the call really does.
    s.prefs.usb_headset = 3;
    s.prefs.audio_out_device = AUDIO_OUT_USB;
    s.prefs.usb_out_vid = 0x0951;
    s.prefs.usb_out_pid = 0x16c4;
    auto out = discord::call_devices(s, false);
    assert(discord::call_device_selected(s, false, out) == static_cast<int>(out.size()) - 1);
    assert(out.back().status == "HyperX Cloud Flight Wireless Headset connected - PS5 is using it. Saved, but the call uses Automatic");
    // A device the PS5 does not hold: usable on Automatic, informational on Off.
    s.voice.usb_devices = {{1, 2, "DAC", true, false, false, false, ""}};
    assert(!discord::call_devices(s, false)[4].selectable);
    assert(discord::call_devices(s, false)[4].status == "DAC connected - USB headset is Off in Settings > Headsets");
    s.prefs.usb_headset = 0;
    assert(discord::call_devices(s, false)[4].selectable && discord::call_devices(s, false)[4].status == "DAC connected - ready");
    s.voice.usb_devices[0].active = true;
    assert(discord::usb_status_line(s, false) == "DAC connected - in use by this call");
    assert(discord::usb_status_line(s, true) == "No USB microphone connected");
    s.voice.usb_devices.push_back(hyperx);
    assert(discord::usb_status_line(s, false) == "DAC connected - in use by this call (+1 more)");
    // The controller rows play through the overlay's relay only.
    assert(discord::call_devices(s, false)[2].status == "Plays on the controller, through the overlay");
    s.overlay_state = "stopped";
    assert(discord::call_devices(s, false)[2].status == "Needs the overlay, which is not loaded: plays on the console default");
    puts("device rows: PS5-held listed but not selectable, saved pick, Off/Automatic/Always/Manual, status per state passed");
}

int main()
{
    gate();
    machine();
    screen();
    rows();
}
