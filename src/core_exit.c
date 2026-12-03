// SPDX-License-Identifier: AGPL-3.0-or-later
// The core's abnormal exits (core_exit.h).
#include "core_exit.h"

#include <unistd.h>

#include "broadcast.h"
#include "game_audio.h"

void core_abnormal_exit(int status)
{
    bc_rescue_controller();
    // Do not remove ds5-usb.taken here. Rescue cannot verify handback, nor reach a
    // separate worker's USB fd; the next lock holder must recover any surviving marker.
    (void)ga_tv_unmute_now();
    // End the process here: re-raising the signal left a crashed core alive on the console,
    // still holding the control port, so the app could not start a new one ("already running").
    _exit(status);
}

void core_exit_signal(int sig, siginfo_t *info, void *context)
{
    (void)info;
    (void)context;
    core_abnormal_exit(128 + sig);
}

int core_exit_install(void (*crash)(int, siginfo_t *, void *))
{
    static const int crashes[] = {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE};
    int rc = 0;
    // SA_ONSTACK: a thread with an alternate stack (the updater's) logs a stack overflow too.
    struct sigaction action = {.sa_sigaction = crash, .sa_flags = SA_ONSTACK | SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    for (unsigned i = 0; i < sizeof crashes / sizeof *crashes; i++)
        rc |= sigaction(crashes[i], &action, NULL);
    // make stop, a payload manager's kill: the same restore, without a crash report.
    action.sa_sigaction = core_exit_signal;
    rc |= sigaction(SIGTERM, &action, NULL);
    return rc ? -1 : 0;
}
