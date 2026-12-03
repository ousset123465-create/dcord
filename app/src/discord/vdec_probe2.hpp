// ps5-discord - Hardware video decoder probe, stage 2: whose process, and how much memory.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Stage 1 (vdec_probe.hpp, ovl29) got rc 0 from sceVideodec2QueryComputeMemoryInfo, but its
// addresses came "via=core" and its library open logged a code that looked like a failure. Stage 2:
//  1. Finds the app's OWN handle for libSceVideodec2 (the sysmodule's handle, then the app's own
//     module list, then sceKernelLoadStartModule as stage 1 did) and names it with
//     sceKernelGetModuleInfo, all from inside the app.
//  2. Accepts a function address only if the app's own kernel query puts it inside an executable
//     segment of that module (in_own_text=1). An address from the core (which reads the app's
//     library table for the app's pid) is only a lookup: it is used only once the app has verified
//     it itself. Anything not verified: result=blocked_context, nothing is called.
//  3. Logs getpid(), the thread and a run marker around every call; a fault inside a call logs
//     getpid() as seen by the signal handler on the faulting thread.
//  4. Runs, each under guard::call (fault guard + hang watch), logging every rc:
//     QueryComputeMemoryInfo -> direct memory for the compute queue (16K aligned, type 12, prot
//     0x33) -> AllocateComputeQueue -> DecoderConfigInfo (AVC High 5.1, 1920x1088, dpb 4,
//     pipeline 1) -> QueryDecoderMemoryInfo -> STOP. No decoder is created; Create, Decode and
//     Delete are resolved and logged, never called.
// The compute queue and its memory are not released: there is no release call in this stage's list
// and an unproven call is a risk of its own. The app's exit returns both.
//
// Struct layouts: the hardware-verified ProsperoLight transcription (sce_videodec2.h).
// Pure: the system comes in through Stage2Platform; tests/vdec_probe.cpp runs every path.
#pragma once

#include "discord/vdec_guard.hpp"
#include "discord/vdec_probe.hpp"

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace hui::vdec
{

struct ComputeConfigInfo
{
    std::uint64_t size;
    std::uint16_t pipe_id;
    std::uint16_t queue_id;
    std::uint8_t check_memory_type;
    std::uint8_t reserved0;
    std::uint16_t reserved1;
};
static_assert(sizeof(ComputeConfigInfo) == 16, "SceVideodec2ComputeConfigInfo is 16 bytes");

struct DecoderConfigInfo
{
    std::uint64_t size;
    std::uint32_t resource_type;
    std::uint32_t codec_type;
    std::uint32_t profile;
    std::uint32_t max_level;
    std::int32_t max_width;
    std::int32_t max_height;
    std::int32_t max_dpb_frames;
    std::uint32_t pipeline_depth;
    std::uint64_t compute_queue;
    std::uint64_t cpu_affinity;
    std::int32_t cpu_priority;
    std::uint32_t optimize_progressive;
    std::uint32_t check_memory_type;
    std::uint32_t reserved;
};
static_assert(sizeof(DecoderConfigInfo) == 72, "SceVideodec2DecoderConfigInfo is 72 bytes");
static_assert(offsetof(DecoderConfigInfo, compute_queue) == 40 && offsetof(DecoderConfigInfo, cpu_priority) == 56,
              "SceVideodec2DecoderConfigInfo field offsets");

struct DecoderMemoryInfo
{
    std::uint64_t size;
    std::uint64_t cpu_size;
    void *cpu;
    std::uint64_t gpu_size;
    void *gpu;
    std::uint64_t cpu_gpu_size;
    void *cpu_gpu;
    std::uint64_t max_frame_size;
    std::uint32_t frame_alignment;
    std::uint32_t reserved;
};
static_assert(sizeof(DecoderMemoryInfo) == 72, "SceVideodec2DecoderMemoryInfo is 72 bytes");
static_assert(offsetof(DecoderMemoryInfo, max_frame_size) == 56 && offsetof(DecoderMemoryInfo, frame_alignment) == 64,
              "SceVideodec2DecoderMemoryInfo field offsets");

using AllocateQueueFn = std::int32_t (*)(const ComputeConfigInfo *, const ComputeMemoryInfo *, void **);
using QueryDecoderFn = std::int32_t (*)(const DecoderConfigInfo *, DecoderMemoryInfo *);

inline constexpr std::uint64_t kAlign16K = 0x4000;
inline constexpr int kDirectMemoryType = 12; // ProsperoLight alloc_direct
inline constexpr int kProtCpuGpu = 0x33;     // CPU r/w + GPU all
inline constexpr int kProtCpuExec = 0x4;     // SCE_KERNEL_PROT_CPU_EXEC
inline constexpr std::uint64_t kSaneLimit = 256ull << 20; // a size above this is not believed
inline constexpr std::size_t kCalledSymbols = 3;          // kSymbols[0..2] are called, [3..5] never

inline std::uint64_t align16k(std::uint64_t v)
{
    return (v + kAlign16K - 1) & ~(kAlign16K - 1);
}

struct Segment
{
    std::uintptr_t addr = 0;
    std::uint64_t size = 0;
    int prot = 0;
};
struct ModuleView
{
    std::string name;
    Segment seg[4];
    unsigned count = 0;
};
struct RegionView
{
    std::uintptr_t start = 0, end = 0;
    int prot = 0;
    std::string name;
};

// Stage 2 needs these on top of stage 1's Platform. All run in the calling (app) process.
struct Stage2Platform : Platform
{
    virtual int pid() = 0;
    virtual unsigned long long thread_id() = 0;
    // Self-identification for the log, e.g. "title=PPSA99072 app0=yes" (what /app0 maps to here).
    virtual std::string identity() = 0;
    virtual unsigned run_marker() = 0;
    virtual int sysmodule_handle(std::uint16_t id, int *handle) = 0;
    virtual int module_list(std::vector<int> *handles) = 0;
    virtual int module_info(int handle, ModuleView *out) = 0;
    virtual int virtual_query(std::uintptr_t addr, RegionView *out) = 0;
    virtual std::uint64_t direct_memory_size() = 0;
    virtual int allocate_direct(std::uint64_t size, std::uint64_t align, int type, std::int64_t *phys) = 0;
    virtual int map_direct(void **addr, std::uint64_t size, int prot, std::int64_t phys, std::uint64_t align) = 0;
    virtual int release_direct(std::int64_t phys, std::uint64_t size) = 0;
    virtual long call_timeout_ms()
    {
        return 10000;
    }
};

enum class Outcome2
{
    module_unavailable, // no handle of the app's own names libSceVideodec2
    blocked_context,    // a function the stage calls is not verified inside the app's own module
    call_faulted,       // a guarded call faulted; recovered, stopped
    call_hung,          // a guarded call did not return within the timeout
    guard_unavailable,  // the guard could not be set up: nothing risky was called
    query_failed,       // QueryComputeMemoryInfo rc != 0, or a size of 0 / implausible
    alloc_failed,       // direct memory allocate or map failed
    queue_failed,       // AllocateComputeQueue rc != 0
    decoder_query_failed,
    sizes_ok, // QueryDecoderMemoryInfo rc 0: the sizes are in the log
};

inline const char *outcome_name(Outcome2 o)
{
    switch (o)
    {
    case Outcome2::module_unavailable:
        return "module_unavailable";
    case Outcome2::blocked_context:
        return "blocked_context";
    case Outcome2::call_faulted:
        return "call_faulted";
    case Outcome2::call_hung:
        return "call_hung";
    case Outcome2::guard_unavailable:
        return "guard_unavailable";
    case Outcome2::query_failed:
        return "query_failed";
    case Outcome2::alloc_failed:
        return "alloc_failed";
    case Outcome2::queue_failed:
        return "queue_failed";
    case Outcome2::decoder_query_failed:
        return "decoder_query_failed";
    case Outcome2::sizes_ok:
        return "sizes_ok";
    }
    return "unknown";
}

// "libSceVideodec2.sprx" (any case), also without the extension.
inline bool is_videodec2_name(const std::string &name)
{
    static const char want[] = "libscevideodec2";
    if (name.size() < sizeof want - 1)
        return false;
    for (std::size_t i = 0; i < sizeof want - 1; ++i)
        if (std::tolower(static_cast<unsigned char>(name[i])) != want[i])
            return false;
    return name.size() == sizeof want - 1 || name[sizeof want - 1] == '.';
}

// Index of the executable segment of m holding addr, or -1.
inline int text_segment_of(const ModuleView &m, std::uintptr_t addr)
{
    for (unsigned i = 0; i < m.count && i < 4; ++i)
        if (addr >= m.seg[i].addr && addr - m.seg[i].addr < m.seg[i].size && (m.seg[i].prot & kProtCpuExec))
            return static_cast<int>(i);
    return -1;
}
inline int any_segment_of(const ModuleView &m, std::uintptr_t addr)
{
    for (unsigned i = 0; i < m.count && i < 4; ++i)
        if (addr >= m.seg[i].addr && addr - m.seg[i].addr < m.seg[i].size)
            return static_cast<int>(i);
    return -1;
}

namespace detail2
{
struct TimeoutContext
{
    Stage2Platform *p;
    const char *step;
    unsigned marker;
};
// On the watch thread, while the probe thread is still inside the call.
inline void on_timeout(void *c, long ms)
{
    auto *t = static_cast<TimeoutContext *>(c);
    detail::emitf(*t->p, "vdec-probe step=%s timeout after %ld ms: the call has not returned, its thread is left in it "
                         "pid=%d marker=%08x",
                  t->step, ms, t->p->pid(), t->marker);
    detail::emitf(*t->p, "vdec-probe done result=%s step=%s", outcome_name(Outcome2::call_hung), t->step);
}

inline void log_module(Stage2Platform &p, const char *source, int handle, int rc, const ModuleView &m)
{
    char segs[256] = "";
    std::size_t at = 0;
    for (unsigned i = 0; i < m.count && i < 4 && at < sizeof segs; ++i)
    {
        const int n = std::snprintf(segs + at, sizeof segs - at, " seg%u=0x%llx+0x%llx/prot=0x%x", i,
                                    static_cast<unsigned long long>(m.seg[i].addr),
                                    static_cast<unsigned long long>(m.seg[i].size), m.seg[i].prot);
        if (n < 0)
            break;
        at += static_cast<std::size_t>(n);
    }
    detail::emitf(p, "vdec-probe step=modinfo source=%s handle=0x%x rc=0x%08x name=%s segs=%u%s", source,
                  static_cast<unsigned>(handle), static_cast<unsigned>(rc), rc == 0 && !m.name.empty() ? m.name.c_str() : "-",
                  rc == 0 ? m.count : 0u, rc == 0 ? segs : "");
}
} // namespace detail2

// Stage 2, start to end, on the calling thread.
inline Outcome2 run_stage2(Stage2Platform &p, const char *build)
{
    using detail::emitf;
    const unsigned marker = p.run_marker();
    const int pid0 = p.pid();
    const std::string identity = p.identity();
    auto done = [&](Outcome2 o, const char *why) {
        emitf(p, "vdec-probe done result=%s%s%s pid=%d marker=%08x", outcome_name(o), why ? " reason=" : "",
              why ? why : "", p.pid(), marker);
        return o;
    };
    emitf(p, "vdec-probe start stage=2 build=%s marker=%08x", build && *build ? build : "unknown", marker);
    emitf(p, "vdec-probe ctx where=start pid=%d tid=0x%llx %s marker=%08x", pid0, p.thread_id(), identity.c_str(),
          marker);

    // A guarded call: "calling" line first (on disk before the call), then the call under the guard.
    // Returns false (and *stop set) on a fault, a hang or no guard; the caller stops.
    detail2::TimeoutContext tctx{&p, "", marker};
    Outcome2 stop = Outcome2::sizes_ok;
    auto guarded = [&](const char *step, auto &&fn, std::int64_t *rc) -> bool {
        tctx.step = step;
        const int before = p.pid();
        emitf(p, "vdec-probe step=%s calling pid=%d tid=0x%llx marker=%08x", step, before, p.thread_id(), marker);
        auto local = fn;
        const guard::Result r = guard::call(local, p.call_timeout_ms(), detail2::on_timeout, &tctx);
        const int after = p.pid();
        switch (r.kind)
        {
        case guard::Result::Kind::no_guard:
            emitf(p, "vdec-probe step=%s not called: guard setup failed (%d)", step, r.setup_error);
            stop = Outcome2::guard_unavailable;
            done(stop, "guard_setup");
            return false;
        case guard::Result::Kind::faulted:
            emitf(p, "vdec-probe step=%s fault sig=%d addr=0x%llx handler_pid=%d pid_before=%d pid_after=%d "
                     "ms=%ld recovered=1 marker=%08x",
                  step, r.sig, static_cast<unsigned long long>(r.fault_addr), r.handler_pid, before, after,
                  r.elapsed_ms, marker);
            stop = Outcome2::call_faulted;
            done(stop, step);
            return false;
        case guard::Result::Kind::returned:
            break;
        }
        *rc = r.rc;
        if (r.timed_out)
        {
            // The watch already wrote "timeout" and "done result=call_hung".
            emitf(p, "vdec-probe step=%s returned late rc=0x%08x after %ld ms pid=%d: stopped", step,
                  static_cast<unsigned>(r.rc), r.elapsed_ms, after);
            stop = Outcome2::call_hung;
            return false;
        }
        emitf(p, "vdec-probe step=%s returned rc=0x%08x pid_before=%d pid_after=%d same_pid=%d ms=%ld", step,
              static_cast<unsigned>(r.rc), before, after, before == after && before == pid0 ? 1 : 0, r.elapsed_ms);
        return true;
    };

    // 1. The sysmodule, as stage 1.
    const int load_rc = p.load_sysmodule(kSysmoduleVideodec2);
    emitf(p, "vdec-probe step=sysmodule id=0x%04x rc=0x%08x", kSysmoduleVideodec2, static_cast<unsigned>(load_rc));

    // 2. The app's own handle, named by the app's own kernel query.
    int own = -1;
    ModuleView own_view;
    const char *own_source = "none";
    auto consider = [&](const char *source, int handle) {
        ModuleView v;
        const int rc = p.module_info(handle, &v);
        detail2::log_module(p, source, handle, rc, v);
        if (own < 0 && rc == 0 && is_videodec2_name(v.name) && v.count > 0)
        {
            own = handle;
            own_view = v;
            own_source = source;
        }
    };
    int sys_handle = -1;
    const int sys_rc = p.sysmodule_handle(kSysmoduleVideodec2, &sys_handle);
    emitf(p, "vdec-probe step=handle source=sysmodule rc=0x%08x handle=0x%x", static_cast<unsigned>(sys_rc),
          static_cast<unsigned>(sys_handle));
    if (sys_rc == 0 && sys_handle >= 0)
        consider("sysmodule", sys_handle);

    std::vector<int> list;
    const int list_rc = p.module_list(&list);
    int list_handle = -1;
    for (int h : list)
    {
        ModuleView v;
        if (p.module_info(h, &v) == 0 && is_videodec2_name(v.name))
        {
            list_handle = h;
            break;
        }
    }
    emitf(p, "vdec-probe step=handle source=modlist rc=0x%08x count=%zu videodec2_handle=0x%x", static_cast<unsigned>(list_rc),
          list.size(), static_cast<unsigned>(list_handle));
    if (list_handle >= 0)
        consider("modlist", list_handle);

    // Stage 1's open, to classify its code: >= 0 is a handle, < 0 an SCE error.
    std::string path;
    const int open_rc = p.open_library(&path);
    emitf(p, "vdec-probe step=library path=%s rc=0x%08x kind=%s same_as_own=%d", path.empty() ? "-" : path.c_str(),
          static_cast<unsigned>(open_rc), open_rc >= 0 ? "handle" : "error",
          open_rc >= 0 && own >= 0 && open_rc == own ? 1 : 0);
    if (open_rc >= 0)
        consider("loadstart", open_rc);

    emitf(p, "vdec-probe step=own_module handle=0x%x source=%s name=%s", static_cast<unsigned>(own), own_source,
          own >= 0 ? own_view.name.c_str() : "-");
    if (own < 0)
        return done(load_rc != 0 ? Outcome2::module_unavailable : Outcome2::blocked_context,
                    load_rc != 0 ? "no_videodec2_handle" : "own_module_unknown");

    // 3. Resolution, verified in the app.
    void *fn[kSymbolCount] = {};
    bool verified[kSymbolCount] = {};
    for (std::size_t i = 0; i < kSymbolCount; ++i)
    {
        void *local = nullptr;
        const int dlsym_rc = p.dlsym(own, kSymbols[i], &local);
        const bool by_dlsym = dlsym_rc == 0 && local;
        const std::uintptr_t core = p.core_dlsym(kLibrary, kSymbols[i]); // also asked when dlsym worked: compared
        const std::uintptr_t addr = by_dlsym ? reinterpret_cast<std::uintptr_t>(local) : core;
        const int text = addr ? text_segment_of(own_view, addr) : -1;
        const int anyseg = addr ? any_segment_of(own_view, addr) : -1;
        RegionView region;
        const int vq_rc = addr ? p.virtual_query(addr, &region) : -1;
        verified[i] = addr && text >= 0;
        fn[i] = verified[i] ? reinterpret_cast<void *>(addr) : nullptr;
        emitf(p,
              "vdec-probe step=resolve sym=%s dlsym_rc=0x%08x dlsym_addr=0x%llx core_addr=0x%llx match=%s addr=0x%llx "
              "via=%s own_seg=%d in_own_text=%d vq_rc=0x%08x vq=0x%llx-0x%llx/prot=0x%x/%s verified=%d",
              kSymbols[i], static_cast<unsigned>(dlsym_rc),
              static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(local)),
              static_cast<unsigned long long>(core),
              by_dlsym && core ? (core == addr ? "1" : "0") : "-", static_cast<unsigned long long>(addr),
              by_dlsym ? "dlsym" : (core ? "core_read_of_app" : "none"), anyseg, text >= 0 ? 1 : 0,
              static_cast<unsigned>(vq_rc), static_cast<unsigned long long>(region.start),
              static_cast<unsigned long long>(region.end), region.prot,
              vq_rc == 0 && !region.name.empty() ? region.name.c_str() : "-", verified[i] ? 1 : 0);
    }
    for (std::size_t i = 0; i < kCalledSymbols; ++i)
        if (!verified[i])
        {
            char why[96];
            std::snprintf(why, sizeof why, "%s_not_in_own_text", kSymbols[i]);
            return done(Outcome2::blocked_context, why);
        }
    emitf(p, "vdec-probe ctx where=verified pid=%d own_handle=0x%x calls=%zu marker=%08x", p.pid(),
          static_cast<unsigned>(own), kCalledSymbols, marker);

    // 4a. QueryComputeMemoryInfo.
    ComputeMemoryInfo cm{};
    cm.size = sizeof cm;
    std::int64_t rc = 0;
    if (!guarded("query_compute", [&] { return reinterpret_cast<QueryComputeFn>(fn[0])(&cm); }, &rc))
        return stop;
    emitf(p, "vdec-probe step=query_compute rc=0x%08x cpu_gpu_size=%llu (0x%llx) size_after=%llu",
          static_cast<unsigned>(rc), static_cast<unsigned long long>(cm.cpu_gpu_size),
          static_cast<unsigned long long>(cm.cpu_gpu_size), static_cast<unsigned long long>(cm.size));
    if (rc != 0)
        return done(Outcome2::query_failed, "rc");
    if (cm.cpu_gpu_size == 0 || cm.cpu_gpu_size > kSaneLimit)
        return done(Outcome2::query_failed, cm.cpu_gpu_size == 0 ? "size_zero" : "size_implausible");

    // 4b. Direct memory for the compute queue.
    const std::uint64_t cm_bytes = align16k(cm.cpu_gpu_size);
    const std::uint64_t limit = p.direct_memory_size();
    std::int64_t phys = 0;
    if (!guarded("alloc_direct",
                 [&] { return p.allocate_direct(cm_bytes, kAlign16K, kDirectMemoryType, &phys); }, &rc))
        return stop;
    emitf(p, "vdec-probe step=alloc_direct size=%llu (0x%llx) align=0x%llx type=%d limit=0x%llx rc=0x%08x phys=0x%llx",
          static_cast<unsigned long long>(cm_bytes), static_cast<unsigned long long>(cm_bytes),
          static_cast<unsigned long long>(kAlign16K), kDirectMemoryType, static_cast<unsigned long long>(limit),
          static_cast<unsigned>(rc), static_cast<unsigned long long>(phys));
    if (rc != 0)
        return done(Outcome2::alloc_failed, "allocate");
    void *cpu_gpu = nullptr;
    if (!guarded("map_direct", [&] { return p.map_direct(&cpu_gpu, cm_bytes, kProtCpuGpu, phys, kAlign16K); }, &rc))
        return stop;
    emitf(p, "vdec-probe step=map_direct prot=0x%x rc=0x%08x addr=0x%llx", kProtCpuGpu, static_cast<unsigned>(rc),
          static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(cpu_gpu)));
    if (rc != 0 || !cpu_gpu)
    {
        const int rel = p.release_direct(phys, cm_bytes);
        emitf(p, "vdec-probe step=release_direct phys=0x%llx rc=0x%08x", static_cast<unsigned long long>(phys),
              static_cast<unsigned>(rel));
        return done(Outcome2::alloc_failed, "map");
    }
    cm.cpu_gpu_size = cm_bytes;
    cm.cpu_gpu = cpu_gpu;

    // 4c. AllocateComputeQueue.
    ComputeConfigInfo cc{};
    cc.size = sizeof cc;
    void *queue = nullptr;
    if (!guarded("alloc_queue", [&] { return reinterpret_cast<AllocateQueueFn>(fn[1])(&cc, &cm, &queue); }, &rc))
        return stop;
    emitf(p, "vdec-probe step=alloc_queue rc=0x%08x queue=0x%llx pipe=0 queue_id=0 memory=0x%llx+0x%llx",
          static_cast<unsigned>(rc), static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(queue)),
          static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(cpu_gpu)),
          static_cast<unsigned long long>(cm_bytes));
    if (rc != 0)
        return done(Outcome2::queue_failed, "rc");

    // 4d. DecoderConfigInfo and QueryDecoderMemoryInfo.
    DecoderConfigInfo config{};
    config.size = sizeof config;
    config.resource_type = 1; // compute queue path
    config.codec_type = 1;    // AVC
    config.profile = 100;     // High
    config.max_level = 51;    // 5.1
    config.max_width = 1920;
    config.max_height = 1088;
    config.max_dpb_frames = 4;
    config.pipeline_depth = 1;
    config.compute_queue = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(queue));
    config.cpu_affinity = 0x3F;
    config.cpu_priority = 700;
    config.optimize_progressive = 1;
    emitf(p, "vdec-probe step=decoder_config resource=1 codec=1 profile=100 level=51 max=1920x1088 dpb=4 pipeline=1 "
             "queue=0x%llx affinity=0x3f priority=700 progressive=1 size=%llu",
          static_cast<unsigned long long>(config.compute_queue), static_cast<unsigned long long>(config.size));
    DecoderMemoryInfo mem{};
    mem.size = sizeof mem;
    if (!guarded("query_decoder", [&] { return reinterpret_cast<QueryDecoderFn>(fn[2])(&config, &mem); }, &rc))
        return stop;
    emitf(p, "vdec-probe step=query_decoder rc=0x%08x size_after=%llu", static_cast<unsigned>(rc),
          static_cast<unsigned long long>(mem.size));
    if (rc != 0)
        return done(Outcome2::decoder_query_failed, "rc");
    const unsigned long long c16 = align16k(mem.cpu_size), g16 = align16k(mem.gpu_size),
                             cg16 = align16k(mem.cpu_gpu_size), f16 = align16k(mem.max_frame_size);
    emitf(p, "vdec-probe sizes cpu_size=%llu (0x%llx, 16K %llu) gpu_size=%llu (0x%llx, 16K %llu) cpu_gpu_size=%llu "
             "(0x%llx, 16K %llu)",
          static_cast<unsigned long long>(mem.cpu_size), static_cast<unsigned long long>(mem.cpu_size), c16,
          static_cast<unsigned long long>(mem.gpu_size), static_cast<unsigned long long>(mem.gpu_size), g16,
          static_cast<unsigned long long>(mem.cpu_gpu_size), static_cast<unsigned long long>(mem.cpu_gpu_size), cg16);
    emitf(p, "vdec-probe sizes max_frame_size=%llu (0x%llx, 16K %llu) frame_alignment=%u compute_cpu_gpu=%llu",
          static_cast<unsigned long long>(mem.max_frame_size), static_cast<unsigned long long>(mem.max_frame_size), f16,
          mem.frame_alignment, static_cast<unsigned long long>(cm_bytes));
    // What CreateDecoder would need with ProsperoLight's pools (3 AU slots of 8 MiB, 3 frame slots).
    const unsigned long long direct_total = cm_bytes + g16 + cg16 + 3ull * 0x800000 + 3ull * f16;
    emitf(p, "vdec-probe sizes total direct=%llu (%.1f MiB: compute+gpu+cpu_gpu+3x8MiB AU+3 frames) flexible=%llu "
             "(%.1f MiB) not allocated",
          direct_total, static_cast<double>(direct_total) / 1048576.0, c16, static_cast<double>(c16) / 1048576.0);
    return done(Outcome2::sizes_ok, nullptr);
}

} // namespace hui::vdec
