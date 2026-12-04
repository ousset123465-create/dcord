// ps5-discord - The videodec2 probe on the console, stage 4 (logic: discord/vdec_probe4.hpp).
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
#include "discord/vdec_probe4.hpp"
#include "discord/vdec_hw.hpp"
#include "platform/ps5/sce_module.hpp"
#include "platform/ps5/system.hpp"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <pthread.h>
#include <unistd.h>

extern "C"
{
    int sceSysmoduleLoadModule(std::uint16_t id);
    int sceSysmoduleUnloadModule(std::uint16_t id);
    int sceSysmoduleGetModuleHandleInternal(std::uint32_t id, int *handle);
    int sceKernelLoadStartModule(const char *path, std::size_t argc, const void *argv, std::uint32_t flags,
                                 void *option, int *result);
    const char *sceKernelGetFsSandboxRandomWord();
    int sceKernelGetModuleList2(int *handles, std::size_t capacity, std::size_t *count);
    int sceKernelGetModuleInfo(int handle, void *info);
    int sceKernelVirtualQuery(const void *addr, int flags, void *info, std::size_t size);
    std::size_t sceKernelGetDirectMemorySize(void);
    int sceKernelAllocateDirectMemory(off_t search_start, off_t search_end, std::size_t len, std::size_t alignment,
                                      int memory_type, off_t *phys_out);
    int sceKernelMapDirectMemory(void **addr, std::size_t len, int prot, int flags, off_t phys, std::size_t alignment);
    int sceKernelReleaseDirectMemory(off_t start, std::size_t len);
    int sceKernelMapNamedFlexibleMemory(void **addr, std::size_t len, int prot, int flags, const char *name);
    int sceKernelMunmap(void *addr, std::size_t len);
}

namespace hui::ps5
{

namespace
{

constexpr const char *kPrefPath = "/app0/dev/vdec_probe.pref";
constexpr const char *kLogPaths[] = {"/data/dcord/vdec-probe.log", "/app0/dev/vdec-probe.log",
                                     "/download0/hui/vdec-probe.log"};

// SceKernelModuleInfo (libkernel, 0x160 bytes): size, name[256], 4 x {address, size, prot}, count,
// fingerprint[20]. The kernel checks .size; a wrong layout returns an error code, it does not fault.
struct KernelSegment
{
    std::uint64_t address;
    std::uint32_t size;
    std::int32_t prot;
};
struct KernelModuleInfo
{
    std::uint64_t size;
    char name[256];
    KernelSegment segments[4];
    std::uint32_t segment_count;
    std::uint8_t fingerprint[20];
};
static_assert(sizeof(KernelModuleInfo) == 0x160, "SceKernelModuleInfo is 0x160 bytes");

// SceKernelVirtualQueryInfo (0x48 bytes): start, end, offset, protection, memory type, flag bits, name[32].
struct KernelVirtualQueryInfo
{
    std::uint64_t start;
    std::uint64_t end;
    std::int64_t offset;
    std::int32_t protection;
    std::int32_t memory_type;
    std::uint32_t flags;
    char name[32];
    std::uint32_t pad;
};
static_assert(sizeof(KernelVirtualQueryInfo) == 0x48, "SceKernelVirtualQueryInfo is 0x48 bytes");

std::string read_small(const char *path, std::size_t limit = 64);

struct ConsolePlatform final : vdec::Stage3Platform
{
    std::FILE *log = nullptr;

    // probe_log: the probe's own fsync'd file; the hardware decoder (vdec_hw.hpp) logs to the app log only.
    explicit ConsolePlatform(bool probe_log = true)
    {
        if (!probe_log)
            return;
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

    int pid() override
    {
        return static_cast<int>(getpid());
    }

    unsigned long long thread_id() override
    {
        return static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(pthread_self()));
    }

    // What this process sees as /app0 (only the registered title's process has it mapped to the
    // title's folder) and its sandbox word.
    std::string identity() override
    {
        const std::string param = read_small("/app0/sce_sys/param.json", 8192);
        std::string title = "-";
        const std::size_t key = param.find("\"titleId\"");
        if (key != std::string::npos)
        {
            const std::size_t open = param.find('"', param.find(':', key) + 1);
            const std::size_t close = open == std::string::npos ? open : param.find('"', open + 1);
            if (close != std::string::npos && close - open - 1 <= 16)
                title = param.substr(open + 1, close - open - 1);
        }
        const char *word = sceKernelGetFsSandboxRandomWord();
        return "app0_title=" + title + " sandbox=" + (word && *word ? "yes" : "no");
    }

    unsigned run_marker() override
    {
        timespec t{};
        clock_gettime(CLOCK_REALTIME, &t);
        return static_cast<unsigned>(t.tv_nsec) ^ (static_cast<unsigned>(getpid()) << 20) ^
               static_cast<unsigned>(t.tv_sec);
    }

    int sysmodule_handle(std::uint16_t id, int *handle) override
    {
        return sceSysmoduleGetModuleHandleInternal(id, handle);
    }

    int module_list(std::vector<int> *handles) override
    {
        handles->assign(256, -1);
        std::size_t count = 0;
        const int rc = sceKernelGetModuleList2(handles->data(), handles->size(), &count);
        handles->resize(rc == 0 && count <= 256 ? count : 0);
        return rc;
    }

    int module_info(int handle, vdec::ModuleView *out) override
    {
        KernelModuleInfo info{};
        info.size = sizeof info;
        const int rc = sceKernelGetModuleInfo(handle, &info);
        if (rc != 0)
            return rc;
        info.name[sizeof info.name - 1] = 0;
        out->name = info.name;
        out->count = info.segment_count < 4 ? info.segment_count : 4;
        for (unsigned i = 0; i < out->count; ++i)
            out->seg[i] = {static_cast<std::uintptr_t>(info.segments[i].address), info.segments[i].size,
                           info.segments[i].prot};
        return 0;
    }

    int virtual_query(std::uintptr_t addr, vdec::RegionView *out) override
    {
        KernelVirtualQueryInfo info{};
        const int rc = sceKernelVirtualQuery(reinterpret_cast<const void *>(addr), 0, &info, sizeof info);
        if (rc != 0)
            return rc;
        info.name[sizeof info.name - 1] = 0;
        out->start = static_cast<std::uintptr_t>(info.start);
        out->end = static_cast<std::uintptr_t>(info.end);
        out->prot = info.protection;
        out->name = info.name;
        return 0;
    }

    std::uint64_t direct_memory_size() override
    {
        return sceKernelGetDirectMemorySize();
    }

    int allocate_direct(std::uint64_t size, std::uint64_t align, int type, std::int64_t *phys) override
    {
        off_t start = 0;
        const int rc = sceKernelAllocateDirectMemory(0, static_cast<off_t>(sceKernelGetDirectMemorySize()), size, align,
                                                     type, &start);
        *phys = static_cast<std::int64_t>(start);
        return rc;
    }

    int map_direct(void **addr, std::uint64_t size, int prot, std::int64_t phys, std::uint64_t align) override
    {
        *addr = nullptr;
        return sceKernelMapDirectMemory(addr, size, prot, 0, static_cast<off_t>(phys), align);
    }

    int release_direct(std::int64_t phys, std::uint64_t size) override
    {
        return sceKernelReleaseDirectMemory(static_cast<off_t>(phys), size);
    }

    int map_flexible(void **addr, std::uint64_t size, int prot, const char *name) override
    {
        *addr = nullptr;
        return sceKernelMapNamedFlexibleMemory(addr, size, prot, 0, name);
    }

    int unmap(void *addr, std::uint64_t size) override { return sceKernelMunmap(addr, size); }

    int unload_sysmodule(std::uint16_t id) override { return sceSysmoduleUnloadModule(id); }

    void emit(const char *line) override
    {
        if (!log && std::strncmp(line, "hwdec", 5) == 0)
        {
            sys::log("[HWDEC] %s", line);
            return;
        }
        sys::log("[VDEC] %s", line);
        if (log && std::fprintf(log, "%s\n", line) > 0 && std::fflush(log) == 0)
            fsync(fileno(log)); // on disk before the next step, which may end the app
    }
};

std::string read_small(const char *path, std::size_t limit)
{
    std::string text;
    if (std::FILE *f = std::fopen(path, "rb"))
    {
        text.resize(limit);
        text.resize(std::fread(&text[0], 1, limit, f));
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
        const vdec::Stage4Result result = vdec::run_stage4(platform, build.c_str());
        sys::log("[VDEC] probe finished: pass1=%s pass2=%s", vdec::outcome_name(result.pass[0]),
                 vdec::outcome_name(result.pass[1]));
    }
    catch (...)
    {
        sys::log("[VDEC] probe stopped by an exception");
    }
    return nullptr;
}

} // namespace

std::unique_ptr<vdec::HwBackend> make_hw_backend()
{
    return std::make_unique<vdec::HwDecoder>(std::make_unique<ConsolePlatform>(false));
}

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
    pthread_attr_setstacksize(&attr, 1024 * 1024); // the library calls run on this stack
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    const int rc = pthread_create(&thread, &attr, probe_thread, nullptr);
    pthread_attr_destroy(&attr);
    sys::log("[VDEC] vdec_probe=%d: probe thread start rc=%d", pref, rc);
}

} // namespace hui::ps5
