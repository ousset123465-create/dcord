// ps5-discord - Hardware video decoder probe, stage 3: the first real decode.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Stage 2 (vdec_probe2.hpp, ovl30) ran in the app's own process (same_pid=1 on every call) up to
// sceVideodec2QueryDecoderMemoryInfo and logged what a decoder needs. Stage 3 does the rest, once:
//  1. The stage-2 prologue: the sysmodule, the app's OWN handle for libSceVideodec2 (named by the
//     app's own kernel query), and every function this stage calls (nine) verified inside that
//     module's executable segment. Anything not verified: result=blocked_context, nothing is called.
//  2. QueryComputeMemoryInfo -> compute direct memory (prot 0x33) -> AllocateComputeQueue ->
//     DecoderConfigInfo (exactly stage 2's: AVC High 5.1, 1920x1088, dpb 4, pipeline 1, size 72) ->
//     QueryDecoderMemoryInfo.
//  3. The memory the decoder asked for, every size 16K-rounded, every allocation logged:
//       cpu      sceKernelMapNamedFlexibleMemory, prot 0x03 ("VdecCpu")
//       gpu      direct (type 12, 16K aligned), prot 0x32
//       cpu_gpu  direct, prot 0x33 (skipped when the decoder asks for 0)
//       frames   direct, 3 slots of the 16K-rounded max_frame_size, prot 0x32
//       au       direct, 3 slots of 8 MiB, prot 0x33: the hardware-verified header's crib lists the AU
//                pool under 0x33; the ABI doc's table lists it under 0x32. 0x33 is used because the
//                header is the byte-verified source and the CPU writes the access unit into it (and
//                reads it back to check the copy). The log line says so.
//  4. CreateDecoder, then Reset. Either one non-zero: no decode, teardown, stop.
//  5. ONE access unit (vdec_probe_au.hpp: a real libx264 320x180 Constrained Baseline IDR, SPS+PPS+IDR)
//     copied into AU slot 0 and decoded into frame slot 0. rc 0 with valid==0: Flush once. Then the
//     OutputInfo fields, and when valid: hashes of the first 4 KB of the picture and of the visible
//     luma/chroma rows, compared with the host decode of the same stream.
//  6. Teardown in strict reverse: DeleteDecoder, unmap/release the decoder's allocations (newest first:
//     au, frames, cpu_gpu, gpu, cpu), ReleaseComputeQueue, unmap/release the compute memory, unload the
//     sysmodule (the ABI reference's order). Each rc logged. A step that fails keeps what depends on it mapped
//     (the app's exit returns it) rather than freeing memory the hardware may still own.
// A fault or a hang inside a library or kernel call: stop at once, no teardown (the library's state
// is unknown; the app's exit returns everything). A fault in the probe's own copy or pixel read does
// not touch the library: it is logged and the teardown runs.
// Every line is on disk before the next step (Platform::emit), so the last line of a log cut short by a
// hard crash names the call that died.
//
// Struct layouts: the hardware-verified ProsperoLight transcription (sce_videodec2.h, videodec2-abi.md).
// Pure: the system comes in through Stage3Platform; tests/vdec_probe.cpp runs every path.
#pragma once

#include "discord/vdec_guard.hpp"
#include "discord/vdec_probe.hpp"
#include "discord/vdec_probe2.hpp"
#include "discord/vdec_probe_au.hpp"

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace hui::vdec
{

struct InputData
{
    std::uint64_t size;
    void *au;
    std::uint64_t au_size;
    std::uint64_t pts;
    std::uint64_t dts;
    std::uint64_t attached;
};
static_assert(sizeof(InputData) == 48, "SceVideodec2InputData is 48 bytes");

struct FrameBuffer
{
    std::uint64_t size;
    void *buffer;
    std::uint64_t buffer_size;
    std::uint32_t accepted;
    std::uint32_t reserved;
};
static_assert(sizeof(FrameBuffer) == 32, "SceVideodec2FrameBuffer is 32 bytes");

struct OutputInfo
{
    std::uint64_t size;
    std::uint8_t valid;
    std::uint8_t error;
    std::uint8_t picture_count;
    std::uint8_t padding;
    std::uint32_t codec;
    std::uint32_t width;
    std::uint32_t pitch;
    std::uint32_t height;
    std::uint32_t reserved;
    void *buffer;
    std::uint64_t buffer_size;
    std::uint32_t frame_format;
    std::uint32_t pitch_bytes;
};
static_assert(sizeof(OutputInfo) == 56, "SceVideodec2OutputInfo is 56 bytes");
static_assert(offsetof(OutputInfo, codec) == 12 && offsetof(OutputInfo, buffer) == 32 &&
                  offsetof(OutputInfo, pitch_bytes) == 52,
              "SceVideodec2OutputInfo field offsets");

using CreateDecoderFn = std::int32_t (*)(const DecoderConfigInfo *, const DecoderMemoryInfo *, void **);
using DecodeFn = std::int32_t (*)(void *, InputData *, FrameBuffer *, OutputInfo *);
using DeleteDecoderFn = std::int32_t (*)(void *);
using ReleaseQueueFn = std::int32_t (*)(void *);
using ResetFn = std::int32_t (*)(void *);
using FlushFn = std::int32_t (*)(void *, FrameBuffer *, OutputInfo *);

// Stage 3 resolves and calls all nine. [0..5] are stage 1/2's kSymbols in the same order.
inline constexpr const char *kSymbols3[] = {
    "sceVideodec2QueryComputeMemoryInfo", "sceVideodec2AllocateComputeQueue", "sceVideodec2QueryDecoderMemoryInfo",
    "sceVideodec2CreateDecoder",          "sceVideodec2Decode",               "sceVideodec2DeleteDecoder",
    "sceVideodec2ReleaseComputeQueue",    "sceVideodec2Reset",                "sceVideodec2Flush",
};
inline constexpr std::size_t kSymbolCount3 = sizeof kSymbols3 / sizeof *kSymbols3;
enum Fn3 : std::size_t
{
    kQueryCompute,
    kAllocQueue,
    kQueryDecoder,
    kCreate,
    kDecode,
    kDelete,
    kReleaseQueue,
    kReset,
    kFlush
};

inline constexpr int kProtGpuFrame = 0x32;  // CPU write + GPU all: decoder gpu, frame pool
inline constexpr int kProtFlexible = 0x03;  // CPU r/w: the decoder's cpu workspace
inline constexpr int kProtAuPool = 0x33;    // the header crib's value (the doc table says 0x32)
inline constexpr std::uint64_t kAuSlot = 0x800000; // 8 MiB per AU slot
inline constexpr int kSlots = 3;                   // ProsperoLight's PIPELINE_BUFFER_COUNT
inline constexpr const char *kFlexibleName = "VdecCpu";

// What stage 3 needs on top of stage 2's platform.
struct Stage3Platform : Stage2Platform
{
    virtual int map_flexible(void **addr, std::uint64_t size, int prot, const char *name) = 0;
    virtual int unmap(void *addr, std::uint64_t size) = 0;
    virtual int unload_sysmodule(std::uint16_t id) = 0;
};

enum class Outcome3
{
    module_unavailable,
    blocked_context,
    call_faulted,      // a guarded call faulted; recovered, stopped
    call_hung,         // a guarded call did not return within the timeout
    guard_unavailable, // the guard could not be set up: nothing risky was called
    query_failed,
    alloc_failed, // an allocation or map failed (which one: reason=)
    queue_failed,
    decoder_query_failed,
    sizes_implausible, // a decoder size of 0 or above the sanity limit: nothing allocated for it
    create_failed,     // CreateDecoder rc != 0: no Reset, no Decode
    reset_failed,      // Reset rc != 0: no Decode
    copy_failed,       // the access unit did not land in the AU pool: no Decode
    decode_failed,     // Decode (or the Flush after it) rc != 0
    no_picture,        // rc 0, but valid == 0 after the one Flush
    picture_error,     // valid, but error != 0
    frame_decoded,     // valid, error 0: the OutputInfo and the pixel hashes are in the log
};

inline const char *outcome_name(Outcome3 o)
{
    switch (o)
    {
    case Outcome3::module_unavailable:
        return "module_unavailable";
    case Outcome3::blocked_context:
        return "blocked_context";
    case Outcome3::call_faulted:
        return "call_faulted";
    case Outcome3::call_hung:
        return "call_hung";
    case Outcome3::guard_unavailable:
        return "guard_unavailable";
    case Outcome3::query_failed:
        return "query_failed";
    case Outcome3::alloc_failed:
        return "alloc_failed";
    case Outcome3::queue_failed:
        return "queue_failed";
    case Outcome3::decoder_query_failed:
        return "decoder_query_failed";
    case Outcome3::sizes_implausible:
        return "sizes_implausible";
    case Outcome3::create_failed:
        return "create_failed";
    case Outcome3::reset_failed:
        return "reset_failed";
    case Outcome3::copy_failed:
        return "copy_failed";
    case Outcome3::decode_failed:
        return "decode_failed";
    case Outcome3::no_picture:
        return "no_picture";
    case Outcome3::picture_error:
        return "picture_error";
    case Outcome3::frame_decoded:
        return "frame_decoded";
    }
    return "unknown";
}

// The picture the access unit should decode to (the host's decode); the test passes its own.
struct PictureRef
{
    int width = kAuWidth;
    int height = kAuHeight;
    std::uint64_t luma_fnv = kRefLumaFnv;
    std::uint64_t chroma_fnv = kRefChromaFnv;
};

inline std::uint64_t fnv1a(const std::uint8_t *p, std::size_t n, std::uint64_t h = 0xcbf29ce484222325ull)
{
    for (std::size_t i = 0; i < n; ++i)
    {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}
// FNV-1a over rows x width bytes, each row read at pitch.
inline std::uint64_t fnv1a_rows(const std::uint8_t *p, std::uint64_t pitch, int width, int rows)
{
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (int r = 0; r < rows; ++r)
        h = fnv1a(p + static_cast<std::uint64_t>(r) * pitch, static_cast<std::size_t>(width), h);
    return h;
}

namespace detail3
{
inline void emitf(Platform &p, const char *format, ...) __attribute__((format(printf, 2, 3)));
inline void emitf(Platform &p, const char *format, ...)
{
    char line[640];
    va_list args;
    va_start(args, format);
    const int n = std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (n >= 0)
        p.emit(line);
}

inline unsigned long long ull(const void *v)
{
    return static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(v));
}

struct Region
{
    const char *name = "";
    bool flexible = false;
    int prot = 0;
    std::uint64_t size = 0;
    std::int64_t phys = 0;
    void *addr = nullptr;
    bool allocated = false; // direct: physical range held
    bool mapped = false;
};

inline void hex16(const std::uint8_t *p, char *out)
{
    for (int i = 0; i < 16; ++i)
        std::snprintf(out + i * 2, 3, "%02x", p[i]);
}
} // namespace detail3

// Stage 3, start to end, on the calling thread.
inline Outcome3 run_stage3(Stage3Platform &p, const char *build, const PictureRef &ref = PictureRef{})
{
    using detail3::emitf;
    using detail3::Region;
    using detail3::ull;
    const unsigned marker = p.run_marker();
    const int pid0 = p.pid();
    const std::string identity = p.identity();
    auto done = [&](Outcome3 o, const char *why) {
        emitf(p, "vdec-probe done result=%s%s%s pid=%d marker=%08x", outcome_name(o), why ? " reason=" : "",
              why ? why : "", p.pid(), marker);
        return o;
    };
    emitf(p, "vdec-probe start stage=3 build=%s marker=%08x", build && *build ? build : "unknown", marker);
    emitf(p, "vdec-probe ctx where=start pid=%d tid=0x%llx %s marker=%08x", pid0, p.thread_id(), identity.c_str(),
          marker);

    // ---- The guarded call (stage 2's, plus a result kind the caller acts on) ----
    enum class G
    {
        ok,
        faulted,
        hung,
        no_guard
    };
    detail2::TimeoutContext tctx{&p, "", marker};
    auto guarded = [&](const char *step, auto &&fn, std::int64_t *rc) -> G {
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
            return G::no_guard;
        case guard::Result::Kind::faulted:
            emitf(p, "vdec-probe step=%s fault sig=%d addr=0x%llx handler_pid=%d pid_before=%d pid_after=%d "
                     "ms=%ld recovered=1 marker=%08x",
                  step, r.sig, static_cast<unsigned long long>(r.fault_addr), r.handler_pid, before, after,
                  r.elapsed_ms, marker);
            return G::faulted;
        case guard::Result::Kind::returned:
            break;
        }
        *rc = r.rc;
        if (r.timed_out)
        {
            // The watch already wrote "timeout" and "done result=call_hung".
            emitf(p, "vdec-probe step=%s returned late rc=0x%08x after %ld ms pid=%d: stopped", step,
                  static_cast<unsigned>(r.rc), r.elapsed_ms, after);
            return G::hung;
        }
        emitf(p, "vdec-probe step=%s returned rc=0x%08x pid_before=%d pid_after=%d same_pid=%d ms=%ld", step,
              static_cast<unsigned>(r.rc), before, after, before == after && before == pid0 ? 1 : 0, r.elapsed_ms);
        return G::ok;
    };
    // A library/kernel call that did not return normally: stop now, call nothing more, free nothing
    // (the library's state is unknown; the app's exit returns whatever is still held).
    auto stop_after = [&](G g, const char *step) -> Outcome3 {
        emitf(p, "vdec-probe stopped after=%s how=%s: no further calls, nothing freed", step,
              g == G::hung ? "hung" : (g == G::faulted ? "faulted" : "unguarded"));
        if (g == G::hung)
            return Outcome3::call_hung; // the watch wrote the done line
        return done(g == G::faulted ? Outcome3::call_faulted : Outcome3::guard_unavailable, step);
    };

    // ---- 1. The prologue: sysmodule, the app's own handle, nine functions verified in its text ----
    const int load_rc = p.load_sysmodule(kSysmoduleVideodec2);
    emitf(p, "vdec-probe step=sysmodule id=0x%04x rc=0x%08x", kSysmoduleVideodec2, static_cast<unsigned>(load_rc));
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
    emitf(p, "vdec-probe step=handle source=modlist rc=0x%08x count=%zu videodec2_handle=0x%x",
          static_cast<unsigned>(list_rc), list.size(), static_cast<unsigned>(list_handle));
    if (list_handle >= 0)
        consider("modlist", list_handle);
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
        return done(load_rc != 0 ? Outcome3::module_unavailable : Outcome3::blocked_context,
                    load_rc != 0 ? "no_videodec2_handle" : "own_module_unknown");

    void *fn[kSymbolCount3] = {};
    for (std::size_t i = 0; i < kSymbolCount3; ++i)
    {
        void *local = nullptr;
        const int dlsym_rc = p.dlsym(own, kSymbols3[i], &local);
        const bool by_dlsym = dlsym_rc == 0 && local;
        const std::uintptr_t core = p.core_dlsym(kLibrary, kSymbols3[i]);
        const std::uintptr_t addr = by_dlsym ? reinterpret_cast<std::uintptr_t>(local) : core;
        const int text = addr ? text_segment_of(own_view, addr) : -1;
        const bool verified = addr && text >= 0;
        fn[i] = verified ? reinterpret_cast<void *>(addr) : nullptr;
        emitf(p,
              "vdec-probe step=resolve sym=%s dlsym_rc=0x%08x core_addr=0x%llx match=%s addr=0x%llx via=%s "
              "own_seg=%d in_own_text=%d verified=%d",
              kSymbols3[i], static_cast<unsigned>(dlsym_rc), static_cast<unsigned long long>(core),
              by_dlsym && core ? (core == addr ? "1" : "0") : "-", static_cast<unsigned long long>(addr),
              by_dlsym ? "dlsym" : (core ? "core_read_of_app" : "none"),
              addr ? any_segment_of(own_view, addr) : -1, text >= 0 ? 1 : 0, verified ? 1 : 0);
    }
    for (std::size_t i = 0; i < kSymbolCount3; ++i)
        if (!fn[i])
        {
            char why[96];
            std::snprintf(why, sizeof why, "%s_not_in_own_text", kSymbols3[i]);
            return done(Outcome3::blocked_context, why);
        }
    emitf(p, "vdec-probe ctx where=verified pid=%d own_handle=0x%x calls=%zu marker=%08x", p.pid(),
          static_cast<unsigned>(own), kSymbolCount3, marker);

    // ---- Memory bookkeeping and the teardown ----
    enum RegionId
    {
        kRCompute,
        kRCpu,
        kRGpu,
        kRCpuGpu,
        kRFrames,
        kRAu,
        kRegionCount
    };
    Region regions[kRegionCount];
    int alloc_order[kRegionCount];
    int alloc_count = 0;
    void *queue = nullptr;
    bool have_queue = false;
    void *decoder = nullptr;
    bool have_decoder = false;
    const std::uint64_t limit = p.direct_memory_size();
    std::int64_t rc = 0;

    // Allocates and maps one region; logs both. false: failed (logged; what it held is released).
    // *fatal is set when the failing call faulted or hung: the caller must stop without teardown.
    auto allocate = [&](RegionId id, const char *name, bool flexible, std::uint64_t size, int prot, const char *why,
                        G *fatal) -> bool {
        Region &r = regions[id];
        r.name = name;
        r.flexible = flexible;
        r.prot = prot;
        r.size = size;
        char step[48];
        if (flexible)
        {
            std::snprintf(step, sizeof step, "map_flexible:%s", name);
            const G g = guarded(step, [&] { return p.map_flexible(&r.addr, size, prot, kFlexibleName); }, &rc);
            if (g != G::ok)
            {
                *fatal = g;
                return false;
            }
            emitf(p, "vdec-probe alloc name=%s kind=flexible size=%llu (0x%llx) prot=0x%02x label=%s rc=0x%08x "
                     "addr=0x%llx phys=-(flexible) addr_16k_aligned=%d%s%s",
                  name, static_cast<unsigned long long>(size), static_cast<unsigned long long>(size), prot,
                  kFlexibleName, static_cast<unsigned>(rc), ull(r.addr),
                  (reinterpret_cast<std::uintptr_t>(r.addr) & (kAlign16K - 1)) == 0 ? 1 : 0, why ? " " : "",
                  why ? why : "");
            if (rc != 0 || !r.addr)
                return false;
            r.mapped = true;
            alloc_order[alloc_count++] = id;
            return true;
        }
        std::snprintf(step, sizeof step, "alloc_direct:%s", name);
        const G g1 = guarded(step, [&] { return p.allocate_direct(size, kAlign16K, kDirectMemoryType, &r.phys); },
                             &rc);
        if (g1 != G::ok)
        {
            *fatal = g1;
            return false;
        }
        emitf(p, "vdec-probe alloc name=%s kind=direct size=%llu (0x%llx) align=0x%llx type=%d limit=0x%llx rc=0x%08x "
                 "phys=0x%llx",
              name, static_cast<unsigned long long>(size), static_cast<unsigned long long>(size),
              static_cast<unsigned long long>(kAlign16K), kDirectMemoryType, static_cast<unsigned long long>(limit),
              static_cast<unsigned>(rc), static_cast<unsigned long long>(r.phys));
        if (rc != 0)
            return false;
        r.allocated = true;
        alloc_order[alloc_count++] = id;
        std::snprintf(step, sizeof step, "map_direct:%s", name);
        const G g2 = guarded(step, [&] { return p.map_direct(&r.addr, size, prot, r.phys, kAlign16K); }, &rc);
        if (g2 != G::ok)
        {
            *fatal = g2;
            return false;
        }
        emitf(p, "vdec-probe map name=%s size=%llu prot=0x%02x rc=0x%08x addr=0x%llx align=0x%llx addr_16k_aligned=%d "
                 "phys=0x%llx%s%s",
              name, static_cast<unsigned long long>(size), prot, static_cast<unsigned>(rc), ull(r.addr),
              static_cast<unsigned long long>(kAlign16K),
              (reinterpret_cast<std::uintptr_t>(r.addr) & (kAlign16K - 1)) == 0 ? 1 : 0,
              static_cast<unsigned long long>(r.phys), why ? " " : "", why ? why : "");
        if (rc != 0 || !r.addr)
            return false; // the physical range is released by the teardown
        r.mapped = true;
        return true;
    };

    // Strict reverse of the setup: DeleteDecoder, the decoder's regions newest first (au, frames,
    // cpu_gpu, gpu, cpu), ReleaseComputeQueue, the compute region, the sysmodule (the ABI reference's
    // teardown order). Returns false when a call in it faulted or hung (then it stopped where it was).
    bool teardown_clean = true;
    Outcome3 stopped = Outcome3::call_faulted; // what a teardown call that faulted or hung ended as
    auto halt = [&](G g, const char *step) {
        stopped = stop_after(g, step);
        teardown_clean = false;
        return false;
    };
    // One region: unmap, then (direct) release. false: a call faulted or hung (halt already ran).
    auto release_region = [&](int id, bool owner_gone) -> bool {
        Region &r = regions[id];
        if (!owner_gone)
        {
            emitf(p, "vdec-probe teardown region=%s kept: its %s was not released", r.name,
                  id == kRCompute ? "compute queue" : "decoder");
            teardown_clean = false;
            return true;
        }
        char step[48];
        bool unmapped = !r.mapped;
        if (r.mapped)
        {
            std::snprintf(step, sizeof step, "unmap:%s", r.name);
            const G g = guarded(step, [&] { return p.unmap(r.addr, r.size); }, &rc);
            if (g != G::ok)
                return halt(g, step);
            emitf(p, "vdec-probe teardown step=unmap region=%s addr=0x%llx size=0x%llx rc=0x%08x", r.name, ull(r.addr),
                  static_cast<unsigned long long>(r.size), static_cast<unsigned>(rc));
            unmapped = rc == 0;
            r.mapped = !unmapped;
        }
        if (r.allocated)
        {
            if (!unmapped)
            {
                emitf(p, "vdec-probe teardown region=%s release skipped: still mapped", r.name);
                teardown_clean = false;
                return true;
            }
            std::snprintf(step, sizeof step, "release_direct:%s", r.name);
            const G g = guarded(step, [&] { return p.release_direct(r.phys, r.size); }, &rc);
            if (g != G::ok)
                return halt(g, step);
            emitf(p, "vdec-probe teardown step=release_direct region=%s phys=0x%llx size=0x%llx rc=0x%08x", r.name,
                  static_cast<unsigned long long>(r.phys), static_cast<unsigned long long>(r.size),
                  static_cast<unsigned>(rc));
            r.allocated = rc != 0;
        }
        if (r.mapped || r.allocated)
            teardown_clean = false;
        return true;
    };
    auto teardown = [&]() -> bool {
        emitf(p, "vdec-probe teardown start decoder=%d queue=%d regions=%d order=delete,regions_newest_first,"
                 "release_queue,compute,unload",
              have_decoder ? 1 : 0, have_queue ? 1 : 0, alloc_count);
        bool decoder_gone = true, queue_gone = true;
        if (have_decoder)
        {
            const G g = guarded("delete_decoder", [&] { return reinterpret_cast<DeleteDecoderFn>(fn[kDelete])(decoder); },
                                &rc);
            if (g != G::ok)
                return halt(g, "delete_decoder");
            emitf(p, "vdec-probe teardown step=delete_decoder rc=0x%08x decoder=0x%llx", static_cast<unsigned>(rc),
                  ull(decoder));
            decoder_gone = rc == 0;
            have_decoder = !decoder_gone;
        }
        // The decoder's regions, newest first (the compute region, always the first allocation, is not one).
        for (int k = alloc_count - 1; k >= 0; --k)
            if (alloc_order[k] != kRCompute && !release_region(alloc_order[k], decoder_gone))
                return false;
        if (have_queue)
        {
            if (!decoder_gone)
            {
                emitf(p, "vdec-probe teardown step=release_queue skipped: the decoder was not deleted");
                queue_gone = false;
            }
            else
            {
                const G g = guarded("release_queue",
                                    [&] { return reinterpret_cast<ReleaseQueueFn>(fn[kReleaseQueue])(queue); }, &rc);
                if (g != G::ok)
                    return halt(g, "release_queue");
                emitf(p, "vdec-probe teardown step=release_queue rc=0x%08x queue=0x%llx", static_cast<unsigned>(rc),
                      ull(queue));
                queue_gone = rc == 0;
                have_queue = !queue_gone;
            }
        }
        for (int k = alloc_count - 1; k >= 0; --k)
            if (alloc_order[k] == kRCompute && !release_region(kRCompute, queue_gone))
                return false;
        if (!teardown_clean || have_decoder || have_queue)
        {
            teardown_clean = false;
            emitf(p, "vdec-probe teardown step=unload skipped: something above is still held");
        }
        else
        {
            const G g = guarded("unload_sysmodule", [&] { return p.unload_sysmodule(kSysmoduleVideodec2); }, &rc);
            if (g != G::ok)
                return halt(g, "unload_sysmodule");
            emitf(p, "vdec-probe teardown step=unload id=0x%04x rc=0x%08x", kSysmoduleVideodec2,
                  static_cast<unsigned>(rc));
        }
        emitf(p, "vdec-probe teardown done clean=%d", teardown_clean ? 1 : 0);
        return true;
    };
    // An rc failure after something is held: teardown, then the done line.
    auto fail = [&](Outcome3 o, const char *why) -> Outcome3 {
        if (!teardown())
            return stopped; // stop_after wrote the done line (or the watch did, for a hang)
        return done(o, why);
    };
    auto fatal_stop = [&](G g, const char *step) -> Outcome3 { return stop_after(g, step); };

    // ---- 2. Compute queue and decoder sizes (stage 2's sequence) ----
    ComputeMemoryInfo cm{};
    cm.size = sizeof cm;
    G g = guarded("query_compute", [&] { return reinterpret_cast<QueryComputeFn>(fn[kQueryCompute])(&cm); }, &rc);
    if (g != G::ok)
        return fatal_stop(g, "query_compute");
    emitf(p, "vdec-probe step=query_compute rc=0x%08x cpu_gpu_size=%llu (0x%llx) size_after=%llu",
          static_cast<unsigned>(rc), static_cast<unsigned long long>(cm.cpu_gpu_size),
          static_cast<unsigned long long>(cm.cpu_gpu_size), static_cast<unsigned long long>(cm.size));
    if (rc != 0)
        return fail(Outcome3::query_failed, "rc");
    if (cm.cpu_gpu_size == 0 || cm.cpu_gpu_size > kSaneLimit)
        return fail(Outcome3::query_failed, cm.cpu_gpu_size == 0 ? "size_zero" : "size_implausible");
    const std::uint64_t cm_bytes = align16k(cm.cpu_gpu_size);
    G fatal = G::ok;
    if (!allocate(kRCompute, "compute", false, cm_bytes, kProtCpuGpu, nullptr, &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:compute") : fail(Outcome3::alloc_failed, "compute");
    cm.cpu_gpu_size = cm_bytes;
    cm.cpu_gpu = regions[kRCompute].addr;
    ComputeConfigInfo cc{};
    cc.size = sizeof cc;
    g = guarded("alloc_queue", [&] { return reinterpret_cast<AllocateQueueFn>(fn[kAllocQueue])(&cc, &cm, &queue); },
                &rc);
    if (g != G::ok)
        return fatal_stop(g, "alloc_queue");
    emitf(p, "vdec-probe step=alloc_queue rc=0x%08x queue=0x%llx pipe=0 queue_id=0 memory=0x%llx+0x%llx",
          static_cast<unsigned>(rc), ull(queue), ull(cm.cpu_gpu), static_cast<unsigned long long>(cm_bytes));
    if (rc != 0)
        return fail(Outcome3::queue_failed, "rc");
    have_queue = true;

    DecoderConfigInfo config{};
    config.size = sizeof config;
    config.resource_type = 1;
    config.codec_type = 1;
    config.profile = 100;
    config.max_level = 51;
    config.max_width = 1920;
    config.max_height = 1088;
    config.max_dpb_frames = 4;
    config.pipeline_depth = 1;
    config.compute_queue = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(queue));
    config.cpu_affinity = 0x3F;
    config.cpu_priority = 700;
    config.optimize_progressive = 1;
    emitf(p, "vdec-probe step=decoder_config resource=1 codec=1 profile=100 level=51 max=1920x1088 dpb=4 pipeline=1 "
             "queue=0x%llx affinity=0x3f priority=700 progressive=1 check_memory_type=0 size=%llu",
          static_cast<unsigned long long>(config.compute_queue), static_cast<unsigned long long>(config.size));
    DecoderMemoryInfo mem{};
    mem.size = sizeof mem;
    g = guarded("query_decoder", [&] { return reinterpret_cast<QueryDecoderFn>(fn[kQueryDecoder])(&config, &mem); },
                &rc);
    if (g != G::ok)
        return fatal_stop(g, "query_decoder");
    emitf(p, "vdec-probe step=query_decoder rc=0x%08x size_after=%llu cpu_size=%llu gpu_size=%llu cpu_gpu_size=%llu "
             "max_frame_size=%llu frame_alignment=%u",
          static_cast<unsigned>(rc), static_cast<unsigned long long>(mem.size),
          static_cast<unsigned long long>(mem.cpu_size), static_cast<unsigned long long>(mem.gpu_size),
          static_cast<unsigned long long>(mem.cpu_gpu_size), static_cast<unsigned long long>(mem.max_frame_size),
          mem.frame_alignment);
    if (rc != 0)
        return fail(Outcome3::decoder_query_failed, "rc");
    auto sane = [](std::uint64_t v, bool zero_ok) { return (zero_ok || v != 0) && v <= kSaneLimit; };
    if (!sane(mem.cpu_size, false) || !sane(mem.gpu_size, false) || !sane(mem.cpu_gpu_size, true) ||
        !sane(mem.max_frame_size, false) || mem.frame_alignment > kAlign16K)
        return fail(Outcome3::sizes_implausible, "decoder_sizes");

    // ---- 3. The decoder's memory ----
    const std::uint64_t c16 = align16k(mem.cpu_size), g16 = align16k(mem.gpu_size),
                        cg16 = align16k(mem.cpu_gpu_size), f16 = align16k(mem.max_frame_size);
    emitf(p, "vdec-probe plan cpu=%llu (flexible 0x03) gpu=%llu (0x32) cpu_gpu=%llu (0x33) frames=3x%llu (0x32) "
             "au=3x%llu (0x33)",
          static_cast<unsigned long long>(c16), static_cast<unsigned long long>(g16),
          static_cast<unsigned long long>(cg16), static_cast<unsigned long long>(f16),
          static_cast<unsigned long long>(kAuSlot));
    if (!allocate(kRCpu, "cpu", true, c16, kProtFlexible, nullptr, &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:cpu") : fail(Outcome3::alloc_failed, "cpu");
    if (!allocate(kRGpu, "gpu", false, g16, kProtGpuFrame, nullptr, &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:gpu") : fail(Outcome3::alloc_failed, "gpu");
    if (cg16 != 0)
    {
        if (!allocate(kRCpuGpu, "cpu_gpu", false, cg16, kProtCpuGpu, nullptr, &fatal))
            return fatal != G::ok ? fatal_stop(fatal, "alloc:cpu_gpu") : fail(Outcome3::alloc_failed, "cpu_gpu");
    }
    else
        emitf(p, "vdec-probe alloc name=cpu_gpu skipped: the decoder asked for 0 bytes");
    if (!allocate(kRFrames, "frames", false, f16 * kSlots, kProtGpuFrame, nullptr, &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:frames") : fail(Outcome3::alloc_failed, "frames");
    if (!allocate(kRAu, "au", false, kAuSlot * kSlots, kProtAuPool,
                  "prot_source=header_crib(doc_table_says_0x32,cpu_writes_and_reads_back_the_au)", &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:au") : fail(Outcome3::alloc_failed, "au");
    auto *const frames = static_cast<std::uint8_t *>(regions[kRFrames].addr);
    auto *const au_pool = static_cast<std::uint8_t *>(regions[kRAu].addr);
    for (int s = 0; s < kSlots; ++s)
        emitf(p, "vdec-probe slot=%d frame=0x%llx+0x%llx au=0x%llx+0x%llx frame_alignment_ok=%d", s,
              ull(frames + s * f16), static_cast<unsigned long long>(f16), ull(au_pool + s * kAuSlot),
              static_cast<unsigned long long>(kAuSlot),
              mem.frame_alignment == 0 || (reinterpret_cast<std::uintptr_t>(frames + s * f16) % mem.frame_alignment) == 0
                  ? 1
                  : 0);
    const unsigned long long direct_total = cm_bytes + g16 + cg16 + kSlots * f16 + kSlots * kAuSlot;
    emitf(p, "vdec-probe totals direct=%llu (%.1f MiB) flexible=%llu (%.1f MiB) allocated", direct_total,
          static_cast<double>(direct_total) / 1048576.0, static_cast<unsigned long long>(c16),
          static_cast<double>(c16) / 1048576.0);

    mem.cpu = regions[kRCpu].addr; // cpu_size stays as queried; the mapping is its 16K rounding
    mem.gpu = regions[kRGpu].addr;
    mem.gpu_size = g16;
    if (cg16 != 0)
    {
        mem.cpu_gpu = regions[kRCpuGpu].addr;
        mem.cpu_gpu_size = cg16;
    }

    // ---- 4. CreateDecoder, Reset ----
    emitf(p, "vdec-probe step=create_decoder memory size=%llu cpu=0x%llx+%llu gpu=0x%llx+%llu cpu_gpu=0x%llx+%llu "
             "max_frame_size=%llu frame_alignment=%u config_size=%llu",
          static_cast<unsigned long long>(mem.size), ull(mem.cpu), static_cast<unsigned long long>(mem.cpu_size),
          ull(mem.gpu), static_cast<unsigned long long>(mem.gpu_size), ull(mem.cpu_gpu),
          static_cast<unsigned long long>(mem.cpu_gpu_size), static_cast<unsigned long long>(mem.max_frame_size),
          mem.frame_alignment, static_cast<unsigned long long>(config.size));
    g = guarded("create_decoder",
                [&] { return reinterpret_cast<CreateDecoderFn>(fn[kCreate])(&config, &mem, &decoder); }, &rc);
    if (g != G::ok)
        return fatal_stop(g, "create_decoder");
    emitf(p, "vdec-probe step=create_decoder rc=0x%08x decoder=0x%llx", static_cast<unsigned>(rc), ull(decoder));
    if (rc != 0)
        return fail(Outcome3::create_failed, "rc");
    have_decoder = true;
    g = guarded("reset", [&] { return reinterpret_cast<ResetFn>(fn[kReset])(decoder); }, &rc);
    if (g != G::ok)
        return fatal_stop(g, "reset");
    emitf(p, "vdec-probe step=reset rc=0x%08x", static_cast<unsigned>(rc));
    if (rc != 0)
        return fail(Outcome3::reset_failed, "rc");

    // ---- 5. One access unit ----
    std::int64_t copy_rc = 0;
    g = guarded("copy_au",
                [&] {
                    std::memcpy(au_pool, kAu, kAuSize);
                    return std::memcmp(au_pool, kAu, kAuSize) == 0 ? 0 : 1;
                },
                &copy_rc);
    if (g == G::hung || g == G::no_guard)
        return fatal_stop(g, "copy_au");
    emitf(p, "vdec-probe step=copy_au bytes=%zu to=0x%llx readback_equal=%d faulted=%d stream_fnv=%016llx", kAuSize,
          ull(au_pool), g == G::ok && copy_rc == 0 ? 1 : 0, g == G::faulted ? 1 : 0,
          static_cast<unsigned long long>(fnv1a(kAu, kAuSize)));
    if (g != G::ok || copy_rc != 0)
        return fail(Outcome3::copy_failed, g == G::faulted ? "faulted" : "readback");

    InputData in{};
    in.size = sizeof in;
    in.au = au_pool;
    in.au_size = kAuSize;
    in.pts = 0;
    in.dts = UINT64_MAX;
    in.attached = 0;
    FrameBuffer fb{};
    fb.size = sizeof fb;
    fb.buffer = frames;
    fb.buffer_size = f16;
    OutputInfo out{};
    out.size = sizeof out;
    emitf(p, "vdec-probe step=decode input size=%llu au=0x%llx au_size=%llu pts=0 dts=0x%llx attached=0 frame size=%llu "
             "buffer=0x%llx buffer_size=%llu output size=%llu",
          static_cast<unsigned long long>(in.size), ull(in.au), static_cast<unsigned long long>(in.au_size),
          static_cast<unsigned long long>(in.dts), static_cast<unsigned long long>(fb.size), ull(fb.buffer),
          static_cast<unsigned long long>(fb.buffer_size), static_cast<unsigned long long>(out.size));
    g = guarded("decode", [&] { return reinterpret_cast<DecodeFn>(fn[kDecode])(decoder, &in, &fb, &out); }, &rc);
    if (g != G::ok)
        return fatal_stop(g, "decode");
    const std::int64_t decode_rc = rc;
    emitf(p, "vdec-probe step=decode rc=0x%08x valid=%u error=%u accepted=%u", static_cast<unsigned>(rc), out.valid,
          out.error, fb.accepted);
    if (decode_rc != 0)
        return fail(Outcome3::decode_failed, "decode_rc");
    bool flushed = false;
    if (!out.valid)
    {
        std::memset(&out, 0, sizeof out);
        out.size = sizeof out;
        g = guarded("flush", [&] { return reinterpret_cast<FlushFn>(fn[kFlush])(decoder, &fb, &out); }, &rc);
        if (g != G::ok)
            return fatal_stop(g, "flush");
        flushed = true;
        emitf(p, "vdec-probe step=flush rc=0x%08x valid=%u error=%u accepted=%u", static_cast<unsigned>(rc), out.valid,
              out.error, fb.accepted);
        if (rc != 0)
            return fail(Outcome3::decode_failed, "flush_rc");
    }
    const auto *const slot0 = frames;
    const auto *const buf = static_cast<const std::uint8_t *>(out.buffer);
    const bool in_slot = buf && buf >= slot0 && buf < slot0 + f16;
    emitf(p, "vdec-probe output valid=%u error=%u picture_count=%u codec=%u width=%u height=%u pitch=%u buffer=0x%llx "
             "buffer_size=%llu frame_format=%u pitch_bytes=%u accepted=%u flushed=%d buffer_in_slot0=%d",
          out.valid, out.error, out.picture_count, out.codec, out.width, out.height, out.pitch, ull(out.buffer),
          static_cast<unsigned long long>(out.buffer_size), out.frame_format, out.pitch_bytes, fb.accepted,
          flushed ? 1 : 0, in_slot ? 1 : 0);

    Outcome3 result = !out.valid ? Outcome3::no_picture : (out.error ? Outcome3::picture_error : Outcome3::frame_decoded);
    int luma_match = -1, chroma_match = -1; // -1: not checked
    if (out.valid)
    {
        // Pixel reads (the probe's own code, under the guard: a fault here is logged and the teardown runs).
        struct Px
        {
            std::uint64_t first4k = 0;
            std::size_t first_bytes = 0, nonzero = 0;
            bool luma_checked = false;
            std::uint64_t luma = 0;
            char row0[33] = "-", row90[33] = "-";
            int chroma_count = 0;
            std::uint64_t chroma_off[3] = {}, chroma[3] = {};
        } px;
        const std::uint8_t *const base = in_slot ? buf : slot0; // never read outside slot 0
        const std::uint64_t room = static_cast<std::uint64_t>(slot0 + f16 - base);
        const std::uint64_t pitch = out.pitch_bytes ? out.pitch_bytes : out.pitch;
        std::int64_t px_rc = 0;
        g = guarded("read_pixels",
                    [&] {
                        px.first_bytes = static_cast<std::size_t>(room < 4096 ? room : 4096);
                        px.first4k = fnv1a(base, px.first_bytes);
                        for (std::size_t i = 0; i < px.first_bytes; ++i)
                            px.nonzero += base[i] != 0;
                        const int w = ref.width, h = ref.height;
                        if (in_slot && out.width >= static_cast<std::uint32_t>(w) &&
                            out.height >= static_cast<std::uint32_t>(h) && pitch >= static_cast<std::uint64_t>(w) &&
                            pitch * static_cast<std::uint64_t>(h) <= room)
                        {
                            px.luma_checked = true;
                            px.luma = fnv1a_rows(base, pitch, w, h);
                            detail3::hex16(base, px.row0);
                            detail3::hex16(base + pitch * static_cast<std::uint64_t>(h / 2), px.row90);
                            // Where the chroma plane starts is not documented: try the reported height and
                            // its 16- and 64-row roundings.
                            const std::uint64_t hs[3] = {out.height, (out.height + 15u) & ~15u,
                                                         (out.height + 63u) & ~63u};
                            for (std::uint64_t rows : hs)
                            {
                                const std::uint64_t off = pitch * rows;
                                bool seen = false;
                                for (int k = 0; k < px.chroma_count; ++k)
                                    seen = seen || px.chroma_off[k] == off;
                                if (seen || off + pitch * static_cast<std::uint64_t>(h / 2) > room)
                                    continue;
                                px.chroma_off[px.chroma_count] = off;
                                px.chroma[px.chroma_count++] = fnv1a_rows(base + off, pitch, w, h / 2);
                            }
                        }
                        return 0;
                    },
                    &px_rc);
        if (g == G::hung || g == G::no_guard)
            return fatal_stop(g, "read_pixels");
        if (g == G::faulted)
            emitf(p, "vdec-probe pixels read faulted (the probe's own read of the frame slot, prot 0x%02x): no hashes",
                  kProtGpuFrame);
        else
        {
            emitf(p, "vdec-probe pixels first4k from=0x%llx bytes=%zu fnv=%016llx nonzero=%zu", ull(base),
                  px.first_bytes, static_cast<unsigned long long>(px.first4k), px.nonzero);
            if (px.luma_checked)
            {
                luma_match = px.luma == ref.luma_fnv ? 1 : 0;
                emitf(p, "vdec-probe pixels luma %dx%d pitch=%llu fnv=%016llx ref=%016llx match=%d row0=%s row%d=%s",
                      ref.width, ref.height, static_cast<unsigned long long>(pitch),
                      static_cast<unsigned long long>(px.luma), static_cast<unsigned long long>(ref.luma_fnv),
                      luma_match, px.row0, ref.height / 2, px.row90);
                chroma_match = 0;
                for (int k = 0; k < px.chroma_count; ++k)
                {
                    const int m = px.chroma[k] == ref.chroma_fnv ? 1 : 0;
                    chroma_match |= m;
                    emitf(p, "vdec-probe pixels chroma candidate offset=%llu (rows %llu) fnv=%016llx ref=%016llx match=%d",
                          static_cast<unsigned long long>(px.chroma_off[k]),
                          static_cast<unsigned long long>(pitch ? px.chroma_off[k] / pitch : 0),
                          static_cast<unsigned long long>(px.chroma[k]), static_cast<unsigned long long>(ref.chroma_fnv),
                          m);
                }
            }
            else
                emitf(p, "vdec-probe pixels luma not checked: geometry %ux%u pitch=%llu in_slot=%d does not hold %dx%d",
                      out.width, out.height, static_cast<unsigned long long>(pitch), in_slot ? 1 : 0, ref.width,
                      ref.height);
        }
    }
    emitf(p, "vdec-probe summary decoder_created=1 reset=1 decode_rc=0x%08x flushed=%d valid=%u error=%u luma_match=%d "
             "chroma_match=%d",
          static_cast<unsigned>(decode_rc), flushed ? 1 : 0, out.valid, out.error, luma_match, chroma_match);

    // ---- 6. Teardown ----
    if (!teardown())
        return stopped; // stop_after wrote the done line (or the watch did, for a hang)
    return done(result, nullptr);
}

} // namespace hui::vdec
