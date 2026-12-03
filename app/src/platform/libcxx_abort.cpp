// spot5 - libc++ abort hook for the PS5.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// libc++ calls this where a no-exceptions path cannot throw; the SDK does not
// provide it. On the screen thread the app cannot go on: the fatal teardown releases what the app
// holds and closes the title (deliverables-29, change 2). On another thread, log and park that
// thread as before: the screen goes on, and if it ever waits on the parked thread for good, the
// screen-thread watchdog (main.cpp) runs the same teardown.

#include <cstdarg>
#include <cstdio>

#include "platform/ps5/system.hpp"

namespace std
{
inline namespace __1
{
[[noreturn]] void __libcpp_verbose_abort(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    std::vfprintf(stdout, format, arguments);
    va_end(arguments);
    hui::sys::log("[APP] libc++ abort");
    if (hui::sys::teardown().on_screen_thread())
        hui::sys::fatal("libc++ abort on the screen thread");
    hui::sys::park();
}
} // namespace __1
} // namespace std
