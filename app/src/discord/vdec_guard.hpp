// ps5-discord - A crash and hang guard for one risky call at a time (the videodec2 probe).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// guard::call runs one function on the calling thread with:
//  - a fault guard: SIGSEGV, SIGBUS, SIGILL and SIGFPE raised BY THIS THREAD while the call runs
//    jump back here (sigsetjmp/siglongjmp, on an alternate signal stack). The handler records the
//    signal, the fault address and getpid() as seen from inside the faulting call. A signal on any
//    other thread goes to whatever handler was installed before, as if the guard were not there.
//  - a hang watch: a second thread waits timeout_ms. If the call has not returned by then it calls
//    on_timeout (which logs) and ends. It cannot stop the call: the calling thread stays inside it.
//    If the call returns later, the result says so (timed_out = true).
// The handlers are installed only for the duration of the call and the previous ones restored after.
//
// What it cannot do: a fault the kernel or the GPU takes (a console panic) never reaches a signal
// handler. After a recovered fault the library may hold a lock or half-written state, so callers
// must stop and call nothing else in it.
// POSIX only (pthreads, sigaction): the host test runs the same code as the console.
#pragma once

#include <cerrno>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <ctime>

#include <pthread.h>
#include <unistd.h>

namespace hui::vdec::guard
{

struct Result
{
    enum class Kind
    {
        returned, // the call returned (rc valid); timed_out says whether the watch fired first
        faulted,  // a fault in the call, recovered: sig, fault_addr, handler_pid valid
        no_guard, // the guard could not be set up: the call was NOT made
    } kind = Kind::no_guard;
    std::int64_t rc = 0;
    int sig = 0;
    std::uintptr_t fault_addr = 0;
    int handler_pid = 0; // getpid() inside the signal handler, on the faulting thread
    bool timed_out = false;
    bool watched = false; // the hang watch thread ran
    long elapsed_ms = 0;
    int setup_error = 0; // for no_guard: which step failed (1 sigaltstack, 2 sigaction)
};

namespace detail
{
inline constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE};
inline constexpr int kSignalCount = 4;

inline sigjmp_buf jump;
inline volatile sig_atomic_t armed = 0;
inline pthread_t owner;
inline volatile sig_atomic_t fault_sig = 0;
inline void *volatile fault_addr = nullptr;
inline volatile sig_atomic_t fault_pid = 0;
inline struct sigaction previous[kSignalCount];
inline pthread_mutex_t one_at_a_time = PTHREAD_MUTEX_INITIALIZER;
alignas(16) inline char alt_stack[64 * 1024];

inline void on_signal(int sig, siginfo_t *info, void *context)
{
    if (armed && pthread_equal(pthread_self(), owner))
    {
        armed = 0;
        fault_sig = sig;
        fault_addr = info ? info->si_addr : nullptr;
        fault_pid = static_cast<sig_atomic_t>(getpid());
        siglongjmp(jump, 1);
    }
    // Not the guarded call: behave as the handler that was there before.
    for (int i = 0; i < kSignalCount; ++i)
    {
        if (kSignals[i] != sig)
            continue;
        const struct sigaction &old = previous[i];
        if ((old.sa_flags & SA_SIGINFO) && old.sa_sigaction)
        {
            old.sa_sigaction(sig, info, context);
            return;
        }
        if (!(old.sa_flags & SA_SIGINFO) && old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN)
        {
            old.sa_handler(sig);
            return;
        }
        // SIG_DFL / SIG_IGN: put it back; the faulting instruction runs again and gets it.
        sigaction(sig, &old, nullptr);
        return;
    }
}

inline long now_ms()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<long>(t.tv_sec) * 1000 + t.tv_nsec / 1000000;
}

struct Watch
{
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
    bool done = false;
    bool timed_out = false;
    long timeout_ms = 0;
    void (*on_timeout)(void *, long) = nullptr;
    void *timeout_context = nullptr;
};

inline void *watch_thread(void *arg)
{
    Watch &w = *static_cast<Watch *>(arg);
    timespec deadline{};
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += w.timeout_ms / 1000;
    deadline.tv_nsec += (w.timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L)
    {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&w.lock);
    while (!w.done)
        if (pthread_cond_timedwait(&w.wake, &w.lock, &deadline) == ETIMEDOUT && !w.done)
        {
            w.timed_out = true;
            pthread_mutex_unlock(&w.lock);
            // The calling thread is inside the call and logs nothing until it returns.
            if (w.on_timeout)
                w.on_timeout(w.timeout_context, w.timeout_ms);
            return nullptr;
        }
    pthread_mutex_unlock(&w.lock);
    return nullptr;
}

using Thunk = std::int64_t (*)(void *);

// Kept out of line so nothing of the caller's lives across sigsetjmp. 0: returned, 1: faulted.
__attribute__((noinline)) inline int run_armed(Thunk fn, void *context, volatile std::int64_t *rc)
{
    if (sigsetjmp(jump, 1) != 0)
        return 1;
    owner = pthread_self();
    armed = 1;
    *rc = fn(context);
    armed = 0;
    return 0;
}
} // namespace detail

// One guarded call. on_timeout(timeout_context, timeout_ms) runs on the watch thread if the call has
// not returned within timeout_ms. Calls are serialised: the guard state is process-wide.
inline Result call(detail::Thunk fn, void *context, long timeout_ms, void (*on_timeout)(void *, long),
                   void *timeout_context)
{
    using namespace detail;
    Result r;
    pthread_mutex_lock(&one_at_a_time);

    stack_t alt{}, old_alt{};
    alt.ss_sp = alt_stack;
    alt.ss_size = sizeof alt_stack;
    if (sigaltstack(&alt, &old_alt) != 0)
    {
        r.setup_error = 1;
        pthread_mutex_unlock(&one_at_a_time);
        return r;
    }
    struct sigaction mine{};
    mine.sa_sigaction = on_signal;
    mine.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&mine.sa_mask);
    int installed = 0;
    for (; installed < kSignalCount; ++installed)
        if (sigaction(kSignals[installed], &mine, &previous[installed]) != 0)
            break;
    if (installed != kSignalCount)
    {
        for (int i = 0; i < installed; ++i)
            sigaction(kSignals[i], &previous[i], nullptr);
        sigaltstack(&old_alt, nullptr);
        r.setup_error = 2;
        pthread_mutex_unlock(&one_at_a_time);
        return r;
    }

    Watch watch;
    watch.timeout_ms = timeout_ms;
    watch.on_timeout = on_timeout;
    watch.timeout_context = timeout_context;
    pthread_t watcher;
    r.watched = timeout_ms > 0 && pthread_create(&watcher, nullptr, watch_thread, &watch) == 0;

    fault_sig = 0;
    fault_addr = nullptr;
    fault_pid = 0;
    volatile std::int64_t rc = 0;
    const long started = now_ms();
    const int faulted = run_armed(fn, context, &rc);
    r.elapsed_ms = now_ms() - started;

    for (int i = 0; i < kSignalCount; ++i)
        sigaction(kSignals[i], &previous[i], nullptr);
    sigaltstack(&old_alt, nullptr);

    if (r.watched)
    {
        pthread_mutex_lock(&watch.lock);
        watch.done = true;
        pthread_cond_signal(&watch.wake);
        pthread_mutex_unlock(&watch.lock);
        pthread_join(watcher, nullptr); // also waits for an on_timeout still logging
        r.timed_out = watch.timed_out;
    }
    if (faulted)
    {
        r.kind = Result::Kind::faulted;
        r.sig = fault_sig;
        r.fault_addr = reinterpret_cast<std::uintptr_t>(fault_addr);
        r.handler_pid = fault_pid;
    }
    else
    {
        r.kind = Result::Kind::returned;
        r.rc = rc;
    }
    pthread_mutex_unlock(&one_at_a_time);
    return r;
}

// The same for a callable object (a lambda), through a plain function pointer.
template <typename F>
Result call(F &fn, long timeout_ms, void (*on_timeout)(void *, long), void *timeout_context)
{
    return call([](void *c) -> std::int64_t { return static_cast<std::int64_t>((*static_cast<F *>(c))()); }, &fn,
                timeout_ms, on_timeout, timeout_context);
}

} // namespace hui::vdec::guard
