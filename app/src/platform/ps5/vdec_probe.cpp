// ps5-discord - The videodec2 stage-1 probe on the console (logic: discord/vdec_probe.hpp).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// The pref: the integer in /app0/dev/vdec_probe.pref, which a PC writes as
// /data/homebrew/PPSA99072/dev/vdec_probe.pref ("vdec_probe 1"). Missing or 0: off (default).
//
// The log: plain lines appended to the first of these that opens, named in the log's first
// line; each line flushed and synced before the next step runs. A title's sandbox may have no
// /data, so the install folder and the title's own storage follow it.
// Every line also goes to the app log and klog (sys::log, prefix [VDEC]).
#include "platform/ps5/vdec_probe.hpp"

#include "discord/vdec_probe.hpp"
#include "platform/ps5/sce_module.hpp"
#include "platform/ps5/system.hpp"

#include <cstdio>
#include <string>

#include <pthread.h>
#include <unistd.h>

extern "C"
{
    int sceSysmoduleLoadModule(std::uint16_t id);
    int sceKernelLoadStartModule(const char *path, std::size_t argc, const void *argv, std::uint32_t flags,
                                 void *option, int *result);
    const char *sceKernelGetFsSandboxRandomWord();
}

namespace hui::ps5
{

namespace
{

constexpr const char *kPrefPath = "/app0/dev/vdec_probe.pref";
constexpr const char *kLogPaths[] = {"/data/dcord/vdec-probe.log", "/app0/dev/vdec-probe.log",
                                     "/download0/hui/vdec-probe.log"};

struct ConsolePlatform final : vdec::Platform
{
    std::FILE *log = nullptr;

    ConsolePlatform()
    {
        for (const char *path : kLogPaths)
            if ((log = std::fopen(path, "a")))
            {
                sys::log("[VDEC] log file %s", path);
                break;
            }
        if (!log)
            sys::log("[VDEC] no log file could be opened: the app log only");
    }
    ~ConsolePlatform() override
    {
        if (log)
            std::fclose(log);
    }

    int load_sysmodule(std::uint16_t id) override
    {
        return sceSysmoduleLoadModule(id);
    }

    int open_library(std::string *path) override
    {
        // System libraries sit under the title's sandbox, not /system (as ime.cpp, voice_audio.cpp).
        const char *word = sceKernelGetFsSandboxRandomWord();
        *path = std::string("/") + (word ? word : "") + "/common/lib/" + vdec::kLibrary;
        return sceKernelLoadStartModule(path->c_str(), 0, nullptr, 0, nullptr, nullptr);
    }

    int dlsym(int handle, const char *symbol, void **address) override
    {
        return sceKernelDlsym(handle, symbol, address);
    }

    std::uintptr_t core_dlsym(const char *library, const char *symbol) override
    {
        return ps5::core_dlsym(library, symbol);
    }

    void emit(const char *line) override
    {
        sys::log("[VDEC] %s", line);
        if (log && std::fprintf(log, "%s\n", line) > 0 && std::fflush(log) == 0)
            fsync(fileno(log)); // on disk before the next step, which may end the app
    }
};

std::string read_small(const char *path)
{
    std::string text;
    if (std::FILE *f = std::fopen(path, "rb"))
    {
        char buf[64];
        text.assign(buf, std::fread(buf, 1, sizeof buf, f));
        std::fclose(f);
    }
    return text;
}

void *probe_thread(void *)
{
    // The core answers the by-name lookups dlsym cannot do (sce_module.hpp): give the app's
    // client a few seconds to have it up, off the screen thread.
    sys::sleep_us(5000000);
    try
    {
        std::string build = read_small("/app0/version.txt");
        while (!build.empty() && (build.back() == '\n' || build.back() == '\r' || build.back() == ' '))
            build.pop_back();
        ConsolePlatform platform;
        const vdec::Outcome outcome = vdec::run(platform, build.c_str());
        sys::log("[VDEC] probe finished: %s", vdec::outcome_name(outcome));
    }
    catch (...)
    {
        sys::log("[VDEC] probe stopped by an exception");
    }
    return nullptr;
}

} // namespace

void vdec_probe_start_if_enabled()
{
    const int pref = vdec::parse_pref(read_small(kPrefPath));
    if (pref <= 0)
        return; // the default: nothing logged, nothing started
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0)
    {
        sys::log("[VDEC] probe not started: thread attributes");
        return;
    }
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    const int rc = pthread_create(&thread, &attr, probe_thread, nullptr);
    pthread_attr_destroy(&attr);
    sys::log("[VDEC] vdec_probe=%d: probe thread start rc=%d", pref, rc);
}

} // namespace hui::ps5
