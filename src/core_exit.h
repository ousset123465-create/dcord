// SPDX-License-Identifier: AGPL-3.0-or-later
// Every abnormal end of the core (a crash signal, SIGTERM) gives back what the system would keep
// otherwise, then exits non-zero (deliverables-29/BUILD-LOG.md, change 3):
//   1. the Go Live controller (bc_rescue_controller, as before)
//   2. the TV sound: the system-wide mute the headset path sets (ga_tv_unmute_now)
// Both are async-signal-safe: no locks, no allocation, no log. SIGKILL cannot be caught: then the
// crash marker in /data/dcord makes the next core start unmute (ga_tv_start).
// Left as is on purpose: the console microphone mute a call sets on join (voice.c voice_join). It
// is undone when a call ends normally (voice.c release_try), not here: it takes IPC, which is not
// signal-safe, and unmuting a microphone on a crash would open it without the user knowing. After
// a crash the mic can therefore stay muted: the controller's mute light shows it, and its mute
// button (or the PS5's) turns it back on.
#pragma once
#include <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

// The steps above, then _exit(status). Never returns.
void core_abnormal_exit(int status) __attribute__((noreturn));
// A plain handler: core_abnormal_exit(128 + sig).
void core_exit_signal(int sig, siginfo_t *info, void *context);
// crash for SIGSEGV, SIGBUS, SIGABRT, SIGILL and SIGFPE (it must end in core_abnormal_exit),
// core_exit_signal for SIGTERM. 0, or -1 when a sigaction failed.
int core_exit_install(void (*crash)(int, siginfo_t *, void *));

#ifdef __cplusplus
}
#endif
