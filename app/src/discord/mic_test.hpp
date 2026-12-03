// SPDX-License-Identifier: AGPL-3.0-or-later
// Settings > Voice "Test microphone": who may use the app's one microphone capture (MicGate, held by
// platform/ps5/voice_audio) and what the test's panel says (MicTest). Local only: nothing here, and
// nothing the test asks for, reaches the core or Discord. Pure logic, host-tested (tests/mic_test.cpp).
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace discord
{

enum class MicCapture : std::uint8_t
{
    off,     // no test
    opening, // asked for, no audio yet
    open,    // reading the microphone
    failed,  // the PS5 refused it (MicLevel::error)
    busy,    // refused: a call or a voice message has the microphone
    hidden,  // refused: Dcord is not in front
};

// What the console reports each frame while a test runs.
struct MicLevel
{
    MicCapture capture = MicCapture::off;
    float rms = 0.0f;         // S16 RMS, the loudest grain since the last frame
    std::uint32_t grains = 0; // grains read since the app started: stands still when the PS5 sends nothing
    int error = 0;
};

// Who wants the capture. The UI thread sets it, the microphone thread reads it. There is one handle
// (the microphone thread's), so a call, a voice message and the test can never open a second one.
class MicGate
{
  public:
    static constexpr std::int64_t kTestLeaseUs = 500000; // the panel asks every frame

    void set_call(bool link, bool mic)
    {
        if (link)
            stop_test(); // a call always wins, muted or not
        link_.store(link, std::memory_order_relaxed);
        mic_.store(mic, std::memory_order_relaxed);
    }
    void set_recording(bool on)
    {
        if (on)
            stop_test();
        recording_.store(on, std::memory_order_relaxed);
    }
    // Asked every frame by the open panel. Refused while a call or a voice message is on, or while
    // Dcord is not in front.
    bool ask_test(std::int64_t now_us, bool front)
    {
        refused_ = link_.load(std::memory_order_relaxed) || mic_.load(std::memory_order_relaxed) || recording_.load(std::memory_order_relaxed)
                       ? MicCapture::busy
                   : !front ? MicCapture::hidden
                            : MicCapture::off;
        if (refused_ != MicCapture::off)
        {
            testing_.store(false);
            return false;
        }
        if (!testing_.load())
        {
            capture_.store(MicCapture::opening);
            testing_.store(true);
        }
        asked_us_ = now_us;
        return true;
    }
    // Each frame: the panel went away without a word (an incoming call's card, another screen), or
    // Dcord went behind something.
    void tick(std::int64_t now_us, bool front)
    {
        if (testing_.load() && (!front || now_us - asked_us_ > kTestLeaseUs))
        {
            stop_test();
            refused_ = front ? MicCapture::off : MicCapture::hidden;
        }
    }
    void stop_test()
    {
        testing_.store(false);
        capture_.store(MicCapture::off);
        refused_ = MicCapture::off;
    }

    bool testing() const { return testing_.load(std::memory_order_relaxed); }
    bool recording() const { return recording_.load(std::memory_order_relaxed); }
    // The handle is open while anyone wants it.
    bool wanted() const { return mic_.load(std::memory_order_relaxed) || recording() || testing(); }
    // Audio goes to the call only for the call, and never while a test has the capture.
    bool publish() const { return mic_.load(std::memory_order_relaxed) && !testing(); }

    // The microphone thread's side: what became of the test's capture.
    void opened()
    {
        if (testing()) capture_.store(MicCapture::open);
    }
    void failed(int error)
    {
        error_.store(error);
        if (testing()) capture_.store(MicCapture::failed);
    }
    void grain(float rms)
    {
        if (!testing()) return;
        capture_.store(MicCapture::open);
        float held = rms_.load(std::memory_order_relaxed);
        while (rms > held && !rms_.compare_exchange_weak(held, rms, std::memory_order_relaxed)) {}
        grains_.fetch_add(1, std::memory_order_relaxed);
    }
    MicLevel take()
    {
        MicLevel l;
        l.capture = testing() ? capture_.load() : refused_;
        l.rms = rms_.exchange(0.0f, std::memory_order_relaxed);
        l.grains = grains_.load(std::memory_order_relaxed);
        l.error = error_.load();
        if (!testing()) l.rms = 0.0f;
        return l;
    }

  private:
    std::atomic<bool> link_{false}, mic_{false}, recording_{false}, testing_{false};
    std::atomic<MicCapture> capture_{MicCapture::off};
    std::atomic<float> rms_{0.0f};
    std::atomic<std::uint32_t> grains_{0};
    std::atomic<int> error_{0};
    MicCapture refused_ = MicCapture::off; // UI thread only, as asked_us_
    std::int64_t asked_us_ = 0;
};

// The panel's state machine (UI thread).
class MicTest
{
  public:
    enum class State : std::uint8_t
    {
        idle,
        capturing, // opening, or open and nothing loud enough yet
        detecting,
        silent,
        stopped, // Stop test, the time limit, or a call took the microphone
        failed,
    };
    static constexpr float kSilentAfter = 3.0f, kHold = 0.5f, kNoDataAfter = 4.0f, kLimit = 60.0f;

    // The core's speech gate (src/voice_audio.c RMS_THRESHOLD, 2 dB per sensitivity step).
    static float gate(int sensitivity) { return 150.0f * std::pow(10.0f, -(sensitivity - 5) * 2.0f / 20.0f); }

    State state() const { return state_; }
    // While true the panel asks for the capture (Request::mic_test) every frame.
    bool running() const { return state_ == State::capturing || state_ == State::detecting || state_ == State::silent; }
    float bar() const { return bar_; } // 0..1, as the call's meter: RMS 6000 is full
    const std::string &note() const { return note_; }

    bool start(bool in_call)
    {
        *this = MicTest{};
        if (in_call)
        {
            state_ = State::stopped;
            note_ = kInCall;
            return false;
        }
        state_ = State::capturing;
        return true;
    }
    void stop(const char *why = "Test stopped. The microphone is closed.")
    {
        state_ = State::stopped;
        note_ = why;
        bar_ = 0.0f;
    }
    void update(float dt, const MicLevel &l, bool in_call, int mic_gain, int sensitivity)
    {
        if (!running()) return;
        if (in_call) return stop(kInCall);
        if ((total_ += dt) >= kLimit) return stop("Test stopped after 60 seconds. The microphone is closed.");
        if (l.capture == MicCapture::busy) return stop("The microphone is in use by a call or a voice message.");
        if (l.capture == MicCapture::hidden) return stop("Test stopped: Dcord was not in front.");
        if (l.capture == MicCapture::failed)
        {
            char text[96];
            std::snprintf(text, sizeof text, "The PS5 did not open the microphone (error 0x%08x).", static_cast<unsigned>(l.error));
            return fail(text);
        }
        if (l.capture != MicCapture::open || (seen_ && l.grains == grains_))
        {
            bar_ = std::max(0.0f, bar_ - 2.0f * dt);
            if ((no_data_ += dt) >= kNoDataAfter) fail("The PS5 is not sending any microphone audio.");
            return;
        }
        seen_ = true;
        grains_ = l.grains;
        no_data_ = 0.0f;
        const float heard = l.rms * static_cast<float>(mic_gain) / 5.0f; // as the call would hear it
        bar_ = std::max(std::min(1.0f, heard / 6000.0f), bar_ - 2.0f * dt);
        if (heard > gate(sensitivity))
        {
            quiet_ = 0.0f;
            state_ = State::detecting;
            return;
        }
        quiet_ += dt;
        if (quiet_ >= kSilentAfter) state_ = State::silent;
        else if (state_ == State::detecting && quiet_ >= kHold) state_ = State::capturing;
    }
    std::string status() const
    {
        switch (state_)
        {
        case State::idle: return "";
        case State::capturing: return seen_ ? "Listening. Say something" : "Opening the microphone...";
        case State::detecting: return "Detecting audio";
        case State::silent: return "Silent - check PS5 Settings > Sound > Microphone";
        default: return note_;
        }
    }

  private:
    static constexpr const char *kInCall = "Not available during a call: the call has the microphone.";
    void fail(const char *why)
    {
        state_ = State::failed;
        note_ = why;
        bar_ = 0.0f;
    }
    State state_ = State::idle;
    std::string note_;
    float bar_ = 0.0f, total_ = 0.0f, quiet_ = 0.0f, no_data_ = 0.0f;
    std::uint32_t grains_ = 0;
    bool seen_ = false;
};

} // namespace discord
