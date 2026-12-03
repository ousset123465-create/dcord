// SPDX-License-Identifier: AGPL-3.0-or-later
// The core's abnormal exits (src/core_exit.c; deliverables-29, change 3): a crash signal or SIGTERM
// gives the controller back, then unmutes the TV, then exits non-zero. Each case runs in a child
// process with the real handlers installed; the two restore steps are stubs writing to a pipe.
#include "../src/core_exit.h"

#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int out_fd = -1;
void bc_rescue_controller(void)
{
    if (out_fd >= 0 && write(out_fd, "R", 1) != 1)
        _exit(97);
}
int ga_tv_unmute_now(void)
{
    if (out_fd >= 0 && write(out_fd, "U", 1) != 1)
        _exit(98);
    return 0;
}

enum how { RAISE_SEGV, ABORT, TERM, BUS, FPE };

static void child(enum how how)
{
    assert(core_exit_install(core_exit_signal) == 0);
    switch (how) {
    case RAISE_SEGV:
        raise(SIGSEGV);
        break;
    case ABORT:
        abort();
    case TERM:
        kill(getpid(), SIGTERM);
        break;
    case BUS:
        raise(SIGBUS);
        break;
    case FPE:
        raise(SIGFPE);
        break;
    }
    _exit(99); // a handler that returned
}

static void expect(enum how how, int sig, const char *name)
{
    int p[2];
    assert(pipe(p) == 0);
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(p[0]);
        out_fd = p[1];
        child(how);
    }
    close(p[1]);
    char got[8] = {0};
    size_t n = 0;
    for (ssize_t r; n < sizeof got - 1 && (r = read(p[0], got + n, sizeof got - 1 - n)) > 0;)
        n += (size_t)r;
    close(p[0]);
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    printf("  %-8s exit %d, steps \"%s\"\n", name, WIFEXITED(status) ? WEXITSTATUS(status) : -1, got);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 128 + sig);
    assert(strcmp(got, "RU") == 0); // controller first, then the TV, each once
}

int main(void)
{
    expect(RAISE_SEGV, SIGSEGV, "SIGSEGV");
    expect(ABORT, SIGABRT, "abort()");
    expect(TERM, SIGTERM, "SIGTERM");
    expect(BUS, SIGBUS, "SIGBUS");
    expect(FPE, SIGFPE, "SIGFPE");
    printf("PASS: core abnormal exits: 5 signals, each restores the controller then the TV sound, exit 128+signal\n");
    return 0;
}
