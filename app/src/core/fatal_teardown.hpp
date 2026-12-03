// SPDX-License-Identifier: GPL-3.0-or-later
// What the app does when its screen thread cannot go on: an ordered teardown that ends in an exit,
// instead of a frozen title (deliverables-29/BUILD-LOG.md, change 2).
//
// The steps always run in this order, each at most once per process, whoever asks:
//   release controller -> restore input events -> unmute system audio -> close audio devices ->
//   leave voice -> exit (non-zero where the platform can say so)
// A process fills in the steps it has (main.cpp); an empty step is logged as "nothing to do here".
//
// Callable from the screen thread (a fatal error there) and from a watchdog thread (the screen
// thread stopped). The steps run on a dedicated teardown thread while the caller waits at most
// budget_ms; the exit step then runs on the caller, so a step that hangs cannot stop the exit.
// A second call from another thread returns false at once and must not exit by itself: the first
// caller owns the exit. A second call on the owner's thread (a fatal error inside an inline step)
// carries on with the next step. Steps are claimed before they run, so a step that never returned
// is never started again.
//
// Header only, plain pthreads (as the app's other threads), so the host tests run the real thing.
#pragma once

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <pthread.h>

namespace hui::fatal
{

enum Step : int
{
    release_controller,
    restore_input,
    unmute_output,
    close_audio,
    leave_voice,
    exit_process,
    kSteps
};

inline const char *step_name(int step)
{
    static const char *const names[kSteps] = {"release controller", "restore input events", "unmute system audio",
                                              "close audio devices", "leave voice", "exit"};
    return step >= 0 && step < kSteps ? names[step] : "?";
}

// quiet: the screen thread is known to be waiting inside run() (the fatal error was its own), so
// state it owns may be touched. False when a watchdog called: the screen thread may be anywhere.
using StepFn = void (*)(void *context, bool quiet);
using LogFn = void (*)(const char *line);

inline std::uint64_t monotonic_ms()
{
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000u + static_cast<std::uint64_t>(now.tv_nsec) / 1000000u;
}

class Teardown
{
  public:
    void set(int step, StepFn fn, void *context)
    {
        if (step < 0 || step >= kSteps)
            return;
        context_[step].store(context, std::memory_order_relaxed);
        fn_[step].store(fn, std::memory_order_release);
    }
    void set_log(LogFn log) { log_.store(log, std::memory_order_release); }
    // Steps on the caller's thread instead of a teardown thread (the fallback when none can be
    // made; the tests use it to reach the re-entry path). No budget then.
    void set_steps_inline(bool on) { inline_.store(on, std::memory_order_release); }
    // The thread whose fatal error makes the teardown "quiet" (main.cpp: the screen thread).
    void set_screen_thread(pthread_t thread)
    {
        screen_ = thread;
        screen_known_.store(true, std::memory_order_release);
    }

    // Runs every step not yet run, in order, then the exit step. Returns true when this call owned
    // the teardown and the exit step returned (only in tests: the real one does not return).
    bool run(const char *why, unsigned budget_ms)
    {
        const pthread_t self = pthread_self();
        if (started_.exchange(true, std::memory_order_acq_rel))
        {
            if (owner_known_.load(std::memory_order_acquire) && pthread_equal(owner_, self))
            {
                note("fatal teardown: %s again on the same thread: going on with the next step", why ? why : "?");
                run_steps(quiet_.load(std::memory_order_relaxed));
                run_step(exit_process, quiet_.load(std::memory_order_relaxed));
                return true;
            }
            note("fatal teardown: %s while one is under way: this thread waits for its exit", why ? why : "?");
            return false;
        }
        owner_ = self;
        owner_known_.store(true, std::memory_order_release);
        const bool quiet = screen_known_.load(std::memory_order_acquire) && pthread_equal(self, screen_);
        quiet_.store(quiet, std::memory_order_relaxed);
        note("fatal teardown: %s (%s); steps in order, %u ms budget", why ? why : "?",
             quiet ? "screen thread" : "not the screen thread", budget_ms);
        pthread_t worker;
        if (!inline_.load(std::memory_order_acquire) && pthread_create(&worker, nullptr, worker_main, this) == 0)
        {
            pthread_detach(worker);
            const std::uint64_t until = monotonic_ms() + budget_ms;
            while (!steps_done_.load(std::memory_order_acquire) && monotonic_ms() < until)
            {
                const timespec pause{0, 10 * 1000000};
                nanosleep(&pause, nullptr);
            }
            if (!steps_done_.load(std::memory_order_acquire))
                note("fatal teardown: steps did not finish in %u ms (stuck at: %s): exiting anyway", budget_ms,
                     step_name(current_.load(std::memory_order_relaxed)));
        }
        else
        {
            note("fatal teardown: steps on this thread");
            run_steps(quiet);
        }
        run_step(exit_process, quiet);
        return true;
    }

    // For logs and tests.
    bool started() const { return started_.load(std::memory_order_acquire); }
    bool claimed(int step) const { return step >= 0 && step < kSteps && claimed_[step].load(std::memory_order_acquire); }
    bool finished(int step) const { return step >= 0 && step < kSteps && finished_[step].load(std::memory_order_acquire); }
    int ran_count() const { return ran_.load(std::memory_order_acquire); }
    int ran(int index) const { return index >= 0 && index < kSteps ? order_[index].load(std::memory_order_acquire) : -1; }
    bool quiet() const { return quiet_.load(std::memory_order_relaxed); }
    bool on_screen_thread() const
    {
        return screen_known_.load(std::memory_order_acquire) && pthread_equal(pthread_self(), screen_);
    }

  private:
    static void *worker_main(void *self)
    {
        auto *t = static_cast<Teardown *>(self);
        t->run_steps(t->quiet_.load(std::memory_order_relaxed));
        return nullptr;
    }
    void run_steps(bool quiet)
    {
        for (int step = 0; step < exit_process; ++step)
            run_step(step, quiet);
        steps_done_.store(true, std::memory_order_release);
    }
    void run_step(int step, bool quiet)
    {
        if (claimed_[step].exchange(true, std::memory_order_acq_rel))
            return; // already run, or running on another thread, or it never came back
        current_.store(step, std::memory_order_relaxed);
        order_[ran_.fetch_add(1, std::memory_order_acq_rel)].store(step, std::memory_order_release);
        const StepFn fn = fn_[step].load(std::memory_order_acquire);
        note("fatal teardown: step %d/%d %s%s", step + 1, int(kSteps), step_name(step),
             fn ? "" : ": nothing to do in this process");
        if (fn)
            fn(context_[step].load(std::memory_order_relaxed), quiet);
        finished_[step].store(true, std::memory_order_release);
    }
    void note(const char *format, ...) __attribute__((format(printf, 2, 3)))
    {
        const LogFn log = log_.load(std::memory_order_acquire);
        if (!log)
            return;
        char line[256];
        va_list arguments;
        va_start(arguments, format);
        std::vsnprintf(line, sizeof line, format, arguments);
        va_end(arguments);
        log(line);
    }

    std::atomic<StepFn> fn_[kSteps]{};
    std::atomic<void *> context_[kSteps]{};
    std::atomic<LogFn> log_{nullptr};
    pthread_t screen_{};
    std::atomic<bool> screen_known_{false};
    std::atomic<bool> started_{false}, owner_known_{false}, quiet_{false}, steps_done_{false}, inline_{false};
    pthread_t owner_{};
    std::atomic<bool> claimed_[kSteps]{}, finished_[kSteps]{};
    std::atomic<int> order_[kSteps]{}, ran_{0}, current_{-1};
};

// The screen thread's stall clock. The screen thread beats once per presented frame; a watchdog
// thread calls check() about every tick_ms. It fires once, when no frame came for limit_ms of
// time in front, counted only on regular ticks:
//  - not before the first frame (startup is not watched);
//  - a tick that came more than 3 ticks late means this thread was held too (the title was
//    suspended): that gap is not counted;
//  - in the background or under a system menu (front false) frames may stop on purpose: not
//    counted, and not a reset either.
class StallClock
{
  public:
    StallClock(std::uint64_t limit_ms, std::uint64_t tick_ms) : limit_ms_(limit_ms), tick_ms_(tick_ms) {}
    void beat() { beats_.fetch_add(1, std::memory_order_relaxed); }
    bool check(std::uint64_t now, bool front)
    {
        const std::uint64_t beats = beats_.load(std::memory_order_relaxed);
        if (!ticked_)
        {
            ticked_ = true;
            last_tick_ = now;
            last_beats_ = beats;
            armed_ = beats != 0;
            return false;
        }
        const std::uint64_t gap = now > last_tick_ ? now - last_tick_ : 0;
        last_tick_ = now;
        if (beats != last_beats_)
        {
            last_beats_ = beats;
            stalled_ms_ = 0;
            armed_ = true;
            return false;
        }
        if (!armed_ || fired_ || gap > 3 * tick_ms_ || !front)
            return false;
        stalled_ms_ += gap;
        if (stalled_ms_ < limit_ms_)
            return false;
        fired_ = true;
        return true;
    }
    std::uint64_t stalled_ms() const { return stalled_ms_; }

  private:
    std::atomic<std::uint64_t> beats_{0};
    const std::uint64_t limit_ms_, tick_ms_;
    std::uint64_t last_tick_ = 0, last_beats_ = 0, stalled_ms_ = 0; // watchdog thread only
    bool ticked_ = false, armed_ = false, fired_ = false;
};

} // namespace hui::fatal
