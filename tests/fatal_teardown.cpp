// SPDX-License-Identifier: GPL-3.0-or-later
// The app's fatal teardown (app/src/core/fatal_teardown.hpp; deliverables-29, change 2): the steps
// run in order, each once, whoever calls and however often; a hung step does not stop the exit; the
// screen-thread stall clock fires only on real stalls in front.
#include "core/fatal_teardown.hpp"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unistd.h>

using namespace hui::fatal;

namespace
{
std::atomic<int> g_order[16];
std::atomic<int> g_count{0};
std::atomic<int> g_quiet[kSteps];
std::atomic<int> g_exits{0};
Teardown *g_t = nullptr;
std::atomic<bool> g_hang{false}, g_reenter{false}, g_second_from_step{false};
std::atomic<int> g_second_result{-1};
std::string g_log;
std::mutex g_log_mutex; // the hung step's thread and the owner both log (production: sys::log)

void record(void *context, bool quiet)
{
    const int step = static_cast<int>(reinterpret_cast<std::intptr_t>(context));
    g_quiet[step] = quiet ? 1 : 0;
    g_order[g_count++] = step;
    if (step == exit_process)
        ++g_exits;
    if (step == close_audio && g_hang)
        for (;;)
            usleep(100000); // a step that never comes back
    if (step == restore_input && g_reenter)
        g_t->run("fatal error inside a step", 1000); // on the owner's own thread (inline mode)
    if (step == unmute_output && g_second_from_step)
        g_second_result = g_t->run("second caller", 1000) ? 1 : 0; // the teardown thread: not the owner
}
void log_line(const char *line)
{
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_log += line;
    g_log += '\n';
}
std::size_t logged_at(const char *text)
{
    std::lock_guard<std::mutex> lock(g_log_mutex);
    return g_log.find(text);
}
void reset(Teardown &t)
{
    g_count = 0;
    g_exits = 0;
    for (auto &q : g_quiet)
        q = -1;
    g_t = &t;
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_log.clear();
    for (int s = 0; s < kSteps; ++s)
        t.set(s, record, reinterpret_cast<void *>(static_cast<std::intptr_t>(s)));
    t.set_log(log_line);
}
void expect_in_order()
{
    assert(g_count == kSteps);
    for (int i = 0; i < kSteps; ++i)
        assert(g_order[i] == i);
}
} // namespace

int main()
{
    int cases = 0;
    // From the screen thread: every step once, in order, quiet; then a second call does nothing.
    {
        Teardown t;
        reset(t);
        t.set_screen_thread(pthread_self());
        assert(t.run("swap failed", 2000));
        expect_in_order();
        for (int s = 0; s < kSteps; ++s)
            assert(g_quiet[s] == 1 && t.claimed(s) && t.finished(s));
        // Called twice. The owner's thread again (a second fatal error on the screen thread): every
        // step is claimed, nothing runs. Another thread: false at once, nothing runs.
        t.run("again on the screen thread", 2000);
        assert(g_count == kSteps && g_exits == 1);
        pthread_t other;
        pthread_create(
            &other, nullptr,
            [](void *p) -> void * {
                g_second_result = static_cast<Teardown *>(p)->run("again from another thread", 2000) ? 1 : 0;
                return nullptr;
            },
            &t);
        pthread_join(other, nullptr);
        assert(g_second_result == 0 && g_count == kSteps && g_exits == 1);
        g_second_result = -1;
        assert(logged_at("step 1/6 release controller") < logged_at("step 6/6 exit"));
        ++cases;
    }
    // From a watchdog thread (not the screen thread): same order, not quiet.
    {
        Teardown t;
        reset(t);
        t.set_screen_thread(pthread_self());
        pthread_t watchdog;
        pthread_create(
            &watchdog, nullptr,
            [](void *p) -> void * {
                static_cast<Teardown *>(p)->run("watchdog", 2000);
                return nullptr;
            },
            &t);
        pthread_join(watchdog, nullptr);
        expect_in_order();
        for (int s = 0; s < kSteps; ++s)
            assert(g_quiet[s] == 0);
        ++cases;
    }
    // Empty steps are logged and skipped; the order of the rest holds.
    {
        Teardown t;
        reset(t);
        t.set(restore_input, nullptr, nullptr);
        t.set(unmute_output, nullptr, nullptr);
        assert(t.run("partial process", 2000));
        assert(g_count == kSteps - 2 && g_order[0] == release_controller && g_order[1] == close_audio &&
               g_order[2] == leave_voice && g_order[3] == exit_process);
        assert(logged_at("restore input events: nothing to do in this process") != std::string::npos);
        ++cases;
    }
    // A step that hangs: the exit still runs once the budget is spent, and nothing after the hung
    // step is started twice. A later call starts nothing.
    {
        Teardown t;
        reset(t);
        g_hang = true;
        const std::uint64_t start = monotonic_ms();
        assert(t.run("hang", 300));
        const std::uint64_t took = monotonic_ms() - start;
        assert(took >= 300 && took < 2000);
        assert(g_exits == 1 && t.claimed(close_audio) && !t.finished(close_audio));
        assert(g_order[g_count - 1] == exit_process);
        assert(logged_at("stuck at: close audio devices") != std::string::npos);
        t.run("again", 300); // the owner again: the hung step is not started twice, no second exit
        assert(g_exits == 1 && g_count == kSteps);
        g_hang = false; // the hung test thread stays parked in its loop (detached)
        ++cases;
    }
    // A second caller from another thread while it runs (here: from inside a step on the teardown
    // thread) gets false at once and runs nothing; the order is kept, the exit happens once.
    {
        Teardown t;
        reset(t);
        g_second_from_step = true;
        assert(t.run("first", 2000));
        g_second_from_step = false;
        assert(g_second_result == 0);
        expect_in_order();
        assert(g_exits == 1);
        ++cases;
    }
    // Re-entry on the owner's thread: steps inline, a fatal error inside step 2 calls run() again on
    // the same thread. It carries on with steps 3..6; the outer call then finds them all claimed.
    // Each step once, in order, one exit.
    {
        Teardown t;
        reset(t);
        t.set_steps_inline(true);
        g_reenter = true;
        assert(t.run("owner", 2000));
        g_reenter = false;
        expect_in_order();
        assert(g_exits == 1);
        assert(logged_at("again on the same thread: going on with the next step") != std::string::npos);
        ++cases;
    }
    // The stall clock.
    {
        StallClock c(60000, 1000);
        std::uint64_t now = 1000;
        for (int i = 0; i < 200; ++i) // before the first frame: never
            assert(!c.check(now += 1000, true));
        c.beat();
        assert(!c.check(now += 1000, true));
        for (int i = 0; i < 59; ++i)
            assert(!c.check(now += 1000, true));
        c.beat(); // a frame at 59 s: the clock starts again
        assert(!c.check(now += 1000, true));
        for (int i = 0; i < 30; ++i)
            assert(!c.check(now += 1000, true));
        for (int i = 0; i < 300; ++i) // in the background or under a menu: not counted
            assert(!c.check(now += 1000, false));
        assert(!c.check(now += 600000, true)); // a suspended title: one huge gap, not counted
        for (int i = 0; i < 29; ++i)
            assert(!c.check(now += 1000, true));
        assert(c.check(now += 1000, true)); // 60 s in front without a frame
        assert(!c.check(now += 1000, true)); // once
        ++cases;
    }
    std::printf("PASS: fatal teardown: %d cases (order, each step once, second call, watchdog thread, hung step, "
                "stall clock)\n",
                cases);
    return 0;
}
