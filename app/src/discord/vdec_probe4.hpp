// ps5-discord - Hardware video decoder probe, stage 4: a sequence of frames, no Flush between them.
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Stage 3 (vdec_probe3.hpp, ovl31) decoded ONE IDR in the app's own process. Decode returned rc 0 with
// valid 0, and a Flush returned the picture, bit-identical to the host FFmpeg decode. Stage 4 answers the
// question that leaves open: does the decoder hand pictures back from Decode itself in steady state, or
// only through Flush? It also measures the per-frame cost.
//
// Each pass is stage 3's flow, start to end (prologue, compute queue, decoder sizes, allocations,
// CreateDecoder, Reset, ..., strict reverse teardown, sysmodule unload), with step 5 replaced by:
//  5. The N access units of a real libx264 Constrained Baseline stream (vdec_probe_seq.hpp: one IDR,
//     then P frames), decoded back to back. AU i goes to AU slot i % 3 (copied and read back). The frame
//     slot handed to Decode moves on to the next of the 3 slots only when the decoder takes it
//     (FrameBuffer.accepted). There is NO Flush between frames. Per Decode: rc, valid, error, accepted,
//     picture_count, slots, the call's own microseconds and how many pictures have arrived so far.
//     Every picture that arrives (from Decode or from the end Flush) is hashed at once (the visible
//     luma at the reported pitch, the chroma at the reported height and its 16/64-row roundings) and
//     compared with the host decode of the frame it should be (display order = decode order: no B frames).
//     After the last Decode, Flush is called until it returns no picture (at most inputs - pictures + 1
//     calls), each call logged.
//     Then the timing (per Decode min/median/max/sum in microseconds, first input to first picture,
//     total wall time) and the verdict (pictures from Decode vs from Flush).
// Pass 1: the 320x180 12-frame stream with stage 3's config (AVC High 5.1, 1920x1088, dpb 4, pipeline 1).
// Pass 2: the 1280x720 6-frame stream with the config's maximum set to 1280x720 (its own memory query).
// Pass 2 runs only when pass 1 ended with a clean teardown (no fault, no hang, everything returned).
//
// Safety, unchanged from stage 3: every library and kernel call (and the probe's own AU copy and pixel
// reads) runs under the fault/hang guard. A fault or hang inside a library or kernel call stops the
// probe at once, nothing further called, nothing freed. pid before/after and the run marker on every
// call, every line on disk before the next step. Clock: CLOCK_MONOTONIC in microseconds, read inside the
// guarded call around the library call alone (the guard's own setup is not counted).
#pragma once

#include "discord/vdec_guard.hpp"
#include "discord/vdec_probe.hpp"
#include "discord/vdec_probe2.hpp"
#include "discord/vdec_probe3.hpp"
#include "discord/vdec_probe_seq.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace hui::vdec
{

enum class Outcome4
{
    module_unavailable,
    blocked_context,
    call_faulted,
    call_hung,
    guard_unavailable,
    query_failed,
    alloc_failed,
    queue_failed,
    decoder_query_failed,
    sizes_implausible,
    create_failed,
    reset_failed,
    copy_failed,         // an access unit did not land in its AU slot: no further Decode, no Flush
    decode_failed,       // a Decode or Flush rc != 0 (the end Flush still runs after a Decode rc failure)
    pixel_read_faulted,  // the probe's own read of a picture faulted: no further Decode, no Flush
    no_picture,          // no picture at all, from Decode or Flush
    picture_error,       // a picture with error != 0
    sequence_incomplete, // fewer pictures than inputs after the end Flush
    sequence_mismatch,   // every picture arrived, but at least one hash differs from the host's (or was not checked)
    sequence_ok,         // N inputs, N pictures, error 0, every luma and chroma hash equal to the host's
    skipped,             // the pass did not run (the pass before it did not end clean)
};

inline const char *outcome_name(Outcome4 o)
{
    switch (o)
    {
    case Outcome4::module_unavailable:
        return "module_unavailable";
    case Outcome4::blocked_context:
        return "blocked_context";
    case Outcome4::call_faulted:
        return "call_faulted";
    case Outcome4::call_hung:
        return "call_hung";
    case Outcome4::guard_unavailable:
        return "guard_unavailable";
    case Outcome4::query_failed:
        return "query_failed";
    case Outcome4::alloc_failed:
        return "alloc_failed";
    case Outcome4::queue_failed:
        return "queue_failed";
    case Outcome4::decoder_query_failed:
        return "decoder_query_failed";
    case Outcome4::sizes_implausible:
        return "sizes_implausible";
    case Outcome4::create_failed:
        return "create_failed";
    case Outcome4::reset_failed:
        return "reset_failed";
    case Outcome4::copy_failed:
        return "copy_failed";
    case Outcome4::decode_failed:
        return "decode_failed";
    case Outcome4::pixel_read_faulted:
        return "pixel_read_faulted";
    case Outcome4::no_picture:
        return "no_picture";
    case Outcome4::picture_error:
        return "picture_error";
    case Outcome4::sequence_incomplete:
        return "sequence_incomplete";
    case Outcome4::sequence_mismatch:
        return "sequence_mismatch";
    case Outcome4::sequence_ok:
        return "sequence_ok";
    case Outcome4::skipped:
        return "skipped";
    }
    return "unknown";
}

// One pass: the stream and the decoder's configured maximum (a multiple of 16).
struct PassPlan
{
    const SeqStream *stream;
    std::int32_t max_width;
    std::int32_t max_height;
};
inline constexpr PassPlan kStage4Plans[] = {{&kSeq320, 1920, 1088}, {&kSeq720, 1280, 720}};
inline constexpr int kStage4PassCount = 2;

using ClockUs = std::uint64_t (*)();
inline std::uint64_t monotonic_us()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::uint64_t>(t.tv_sec) * 1000000ull + static_cast<std::uint64_t>(t.tv_nsec) / 1000ull;
}

struct Stage4Result
{
    Outcome4 pass[kStage4PassCount] = {Outcome4::skipped, Outcome4::skipped};
    int passes_run = 0;
};

// The verdict on Decode alone: "yes" when Decode returned every picture but the pipeline's last ones
// (inputs - 1 or more), "partial" when some, "no" when none (every picture came from Flush).
inline const char *steady_state_verdict(int inputs, int from_decode)
{
    if (from_decode == 0)
        return "no";
    return from_decode >= inputs - 1 ? "yes" : "partial";
}

namespace detail4
{
// min, median (the lower middle for an even count), max, sum
struct Stats
{
    std::uint64_t min = 0, median = 0, max = 0, sum = 0;
};
inline Stats stats(std::vector<std::uint64_t> v)
{
    Stats s;
    if (v.empty())
        return s;
    std::sort(v.begin(), v.end());
    s.min = v.front();
    s.max = v.back();
    s.median = v[(v.size() - 1) / 2];
    for (std::uint64_t x : v)
        s.sum += x;
    return s;
}

// What happened to one pass. clean: it ended with a teardown that returned everything (pass 2 may run).
struct PassEnd
{
    Outcome4 outcome = Outcome4::skipped;
    bool clean = false;
};

inline PassEnd run_pass(Stage3Platform &p, int pass, const PassPlan &plan, unsigned marker, int pid0, ClockUs clock)
{
    using detail3::emitf;
    using detail3::Region;
    using detail3::ull;
    const SeqStream &seq = *plan.stream;
    PassEnd end;
    auto done = [&](Outcome4 o, const char *why) {
        emitf(p, "vdec-probe done pass=%d stream=%s result=%s%s%s pid=%d marker=%08x", pass, seq.name, outcome_name(o),
              why ? " reason=" : "", why ? why : "", p.pid(), marker);
        end.outcome = o;
        return end;
    };
    emitf(p, "vdec-probe pass=%d start stream=%s %dx%d frames=%d bytes=%zu config_max=%dx%d marker=%08x", pass, seq.name,
          seq.width, seq.height, seq.frames, seq.size, plan.max_width, plan.max_height, marker);

    // ---- The guarded call (stage 3's) ----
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
            emitf(p, "vdec-probe step=%s returned late rc=0x%08x after %ld ms pid=%d: stopped", step,
                  static_cast<unsigned>(r.rc), r.elapsed_ms, after);
            return G::hung;
        }
        emitf(p, "vdec-probe step=%s returned rc=0x%08x pid_before=%d pid_after=%d same_pid=%d ms=%ld", step,
              static_cast<unsigned>(r.rc), before, after, before == after && before == pid0 ? 1 : 0, r.elapsed_ms);
        return G::ok;
    };
    auto stop_after = [&](G g, const char *step) -> PassEnd {
        emitf(p, "vdec-probe stopped after=%s how=%s: no further calls, nothing freed", step,
              g == G::hung ? "hung" : (g == G::faulted ? "faulted" : "unguarded"));
        if (g == G::hung)
        {
            end.outcome = Outcome4::call_hung; // the watch wrote the done line
            return end;
        }
        return done(g == G::faulted ? Outcome4::call_faulted : Outcome4::guard_unavailable, step);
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
        return done(load_rc != 0 ? Outcome4::module_unavailable : Outcome4::blocked_context,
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
            return done(Outcome4::blocked_context, why);
        }
    emitf(p, "vdec-probe ctx where=verified pid=%d own_handle=0x%x calls=%zu marker=%08x", p.pid(),
          static_cast<unsigned>(own), kSymbolCount3, marker);

    // ---- Memory bookkeeping and the teardown (stage 3's, unchanged) ----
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
            return false;
        r.mapped = true;
        return true;
    };

    bool teardown_clean = true;
    PassEnd stopped;
    auto halt = [&](G g, const char *step) {
        stopped = stop_after(g, step);
        teardown_clean = false;
        return false;
    };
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
    // Teardown, then the done line. clean: the teardown returned everything.
    auto finish = [&](Outcome4 o, const char *why) -> PassEnd {
        if (!teardown())
            return stopped;
        end.clean = teardown_clean;
        return done(o, why);
    };
    auto fatal_stop = [&](G g, const char *step) -> PassEnd { return stop_after(g, step); };

    // ---- 2. Compute queue and decoder sizes ----
    ComputeMemoryInfo cm{};
    cm.size = sizeof cm;
    G g = guarded("query_compute", [&] { return reinterpret_cast<QueryComputeFn>(fn[kQueryCompute])(&cm); }, &rc);
    if (g != G::ok)
        return fatal_stop(g, "query_compute");
    emitf(p, "vdec-probe step=query_compute rc=0x%08x cpu_gpu_size=%llu (0x%llx) size_after=%llu",
          static_cast<unsigned>(rc), static_cast<unsigned long long>(cm.cpu_gpu_size),
          static_cast<unsigned long long>(cm.cpu_gpu_size), static_cast<unsigned long long>(cm.size));
    if (rc != 0)
        return finish(Outcome4::query_failed, "rc");
    if (cm.cpu_gpu_size == 0 || cm.cpu_gpu_size > kSaneLimit)
        return finish(Outcome4::query_failed, cm.cpu_gpu_size == 0 ? "size_zero" : "size_implausible");
    const std::uint64_t cm_bytes = align16k(cm.cpu_gpu_size);
    G fatal = G::ok;
    if (!allocate(kRCompute, "compute", false, cm_bytes, kProtCpuGpu, nullptr, &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:compute") : finish(Outcome4::alloc_failed, "compute");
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
        return finish(Outcome4::queue_failed, "rc");
    have_queue = true;

    DecoderConfigInfo config{};
    config.size = sizeof config;
    config.resource_type = 1;
    config.codec_type = 1;
    config.profile = 100;
    config.max_level = 51;
    config.max_width = plan.max_width;
    config.max_height = plan.max_height;
    config.max_dpb_frames = 4;
    config.pipeline_depth = 1;
    config.compute_queue = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(queue));
    config.cpu_affinity = 0x3F;
    config.cpu_priority = 700;
    config.optimize_progressive = 1;
    emitf(p, "vdec-probe step=decoder_config pass=%d resource=1 codec=1 profile=100 level=51 max=%dx%d dpb=4 "
             "pipeline=1 queue=0x%llx affinity=0x3f priority=700 progressive=1 check_memory_type=0 size=%llu",
          pass, config.max_width, config.max_height, static_cast<unsigned long long>(config.compute_queue),
          static_cast<unsigned long long>(config.size));
    DecoderMemoryInfo mem{};
    mem.size = sizeof mem;
    g = guarded("query_decoder", [&] { return reinterpret_cast<QueryDecoderFn>(fn[kQueryDecoder])(&config, &mem); },
                &rc);
    if (g != G::ok)
        return fatal_stop(g, "query_decoder");
    emitf(p, "vdec-probe step=query_decoder pass=%d max=%dx%d rc=0x%08x size_after=%llu cpu_size=%llu gpu_size=%llu "
             "cpu_gpu_size=%llu max_frame_size=%llu frame_alignment=%u",
          pass, config.max_width, config.max_height, static_cast<unsigned>(rc),
          static_cast<unsigned long long>(mem.size), static_cast<unsigned long long>(mem.cpu_size),
          static_cast<unsigned long long>(mem.gpu_size), static_cast<unsigned long long>(mem.cpu_gpu_size),
          static_cast<unsigned long long>(mem.max_frame_size), mem.frame_alignment);
    if (rc != 0)
        return finish(Outcome4::decoder_query_failed, "rc");
    auto sane = [](std::uint64_t v, bool zero_ok) { return (zero_ok || v != 0) && v <= kSaneLimit; };
    if (!sane(mem.cpu_size, false) || !sane(mem.gpu_size, false) || !sane(mem.cpu_gpu_size, true) ||
        !sane(mem.max_frame_size, false) || mem.frame_alignment > kAlign16K)
        return finish(Outcome4::sizes_implausible, "decoder_sizes");

    // ---- 3. The decoder's memory ----
    const std::uint64_t c16 = align16k(mem.cpu_size), g16 = align16k(mem.gpu_size),
                        cg16 = align16k(mem.cpu_gpu_size), f16 = align16k(mem.max_frame_size);
    emitf(p, "vdec-probe plan cpu=%llu (flexible 0x03) gpu=%llu (0x32) cpu_gpu=%llu (0x33) frames=3x%llu (0x32) "
             "au=3x%llu (0x33)",
          static_cast<unsigned long long>(c16), static_cast<unsigned long long>(g16),
          static_cast<unsigned long long>(cg16), static_cast<unsigned long long>(f16),
          static_cast<unsigned long long>(kAuSlot));
    if (!allocate(kRCpu, "cpu", true, c16, kProtFlexible, nullptr, &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:cpu") : finish(Outcome4::alloc_failed, "cpu");
    if (!allocate(kRGpu, "gpu", false, g16, kProtGpuFrame, nullptr, &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:gpu") : finish(Outcome4::alloc_failed, "gpu");
    if (cg16 != 0)
    {
        if (!allocate(kRCpuGpu, "cpu_gpu", false, cg16, kProtCpuGpu, nullptr, &fatal))
            return fatal != G::ok ? fatal_stop(fatal, "alloc:cpu_gpu") : finish(Outcome4::alloc_failed, "cpu_gpu");
    }
    else
        emitf(p, "vdec-probe alloc name=cpu_gpu skipped: the decoder asked for 0 bytes");
    if (!allocate(kRFrames, "frames", false, f16 * kSlots, kProtGpuFrame, nullptr, &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:frames") : finish(Outcome4::alloc_failed, "frames");
    if (!allocate(kRAu, "au", false, kAuSlot * kSlots, kProtAuPool,
                  "prot_source=header_crib(doc_table_says_0x32,cpu_writes_and_reads_back_the_au)", &fatal))
        return fatal != G::ok ? fatal_stop(fatal, "alloc:au") : finish(Outcome4::alloc_failed, "au");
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
    emitf(p, "vdec-probe totals pass=%d direct=%llu (%.1f MiB) flexible=%llu (%.1f MiB) allocated", pass, direct_total,
          static_cast<double>(direct_total) / 1048576.0, static_cast<unsigned long long>(c16),
          static_cast<double>(c16) / 1048576.0);

    mem.cpu = regions[kRCpu].addr;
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
        return finish(Outcome4::create_failed, "rc");
    have_decoder = true;
    g = guarded("reset", [&] { return reinterpret_cast<ResetFn>(fn[kReset])(decoder); }, &rc);
    if (g != G::ok)
        return fatal_stop(g, "reset");
    emitf(p, "vdec-probe step=reset rc=0x%08x", static_cast<unsigned>(rc));
    if (rc != 0)
        return finish(Outcome4::reset_failed, "rc");

    // ---- 5. The sequence: N Decodes back to back, no Flush between, then Flush until empty ----
    const int n = seq.frames;
    const std::uint8_t *const pool_end = frames + kSlots * f16;
    std::vector<std::uint64_t> decode_us;
    decode_us.reserve(static_cast<std::size_t>(n));
    std::uint64_t flush_us_sum = 0;
    int delivered = 0, from_decode = 0, from_flush = 0, matched = 0, mismatched = 0, errors = 0, unchecked = 0;
    int first_pic_decode = -1, first_pic_flush = -1; // which call returned the first picture
    std::uint64_t t_first_input = 0, t_first_picture = 0;
    int fb_slot = 0; // the frame slot offered next; moves on when the decoder accepts it
    Outcome4 failure = Outcome4::sequence_ok;
    bool failed = false;
    char why[64] = "";
    char step[32];
    emitf(p, "vdec-probe seq start pass=%d stream=%s inputs=%d flush_between=0 au_ring=%d frame_ring=%d "
             "frame_slot_advances_on=accepted",
          pass, seq.name, n, kSlots, kSlots);

    // Hashes one picture (the probe's own read, guarded) and logs it against the frame it should be.
    // false: the read faulted (logged) or a guard failure stopped the pass (*stop set).
    auto check_picture = [&](const OutputInfo &out, const char *via, int call, PassEnd *stop) -> bool {
        const int expect = delivered;
        const auto *const buf = static_cast<const std::uint8_t *>(out.buffer);
        const bool in_pool = buf && buf >= frames && buf < pool_end;
        const long slot = in_pool ? static_cast<long>((buf - frames) / static_cast<std::ptrdiff_t>(f16)) : -1;
        const std::uint64_t room =
            in_pool ? static_cast<std::uint64_t>(frames + (slot + 1) * static_cast<std::ptrdiff_t>(f16) - buf) : 0;
        const std::uint64_t pitch = out.pitch_bytes ? out.pitch_bytes : out.pitch;
        const int w = seq.width, h = seq.height;
        struct Px
        {
            bool checked = false;
            std::uint64_t luma = 0;
            int chroma_count = 0;
            std::uint64_t chroma_rows[3] = {}, chroma[3] = {};
        } px;
        const bool fits = in_pool && out.width >= static_cast<std::uint32_t>(w) &&
                          out.height >= static_cast<std::uint32_t>(h) && pitch >= static_cast<std::uint64_t>(w) &&
                          pitch * static_cast<std::uint64_t>(h) <= room;
        if (fits)
        {
            std::int64_t px_rc = 0;
            std::snprintf(step, sizeof step, "read_pixels#%d", expect);
            const G gr = guarded(step,
                                 [&] {
                                     px.checked = true;
                                     px.luma = fnv1a_rows(buf, pitch, w, h);
                                     const std::uint64_t hs[3] = {out.height, (out.height + 15u) & ~15u,
                                                                  (out.height + 63u) & ~63u};
                                     for (std::uint64_t rows : hs)
                                     {
                                         bool seen = false;
                                         for (int k = 0; k < px.chroma_count; ++k)
                                             seen = seen || px.chroma_rows[k] == rows;
                                         if (seen || pitch * rows + pitch * static_cast<std::uint64_t>(h / 2) > room)
                                             continue;
                                         px.chroma_rows[px.chroma_count] = rows;
                                         px.chroma[px.chroma_count++] = fnv1a_rows(buf + pitch * rows, pitch, w, h / 2);
                                     }
                                     return 0;
                                 },
                                 &px_rc);
            if (g = gr, gr == G::hung || gr == G::no_guard)
            {
                *stop = fatal_stop(gr, step);
                return false;
            }
            if (gr == G::faulted)
            {
                emitf(p, "vdec-probe seq pic pass=%d n=%d via=%s call=%d read faulted (frame slot prot 0x%02x)", pass,
                      expect, via, call, kProtGpuFrame);
                return false;
            }
        }
        const bool have_ref = expect < n;
        const std::uint64_t ref_luma = have_ref ? seq.luma[expect] : 0, ref_chroma = have_ref ? seq.chroma[expect] : 0;
        int luma_match = -1, chroma_match = -1, same_as = -1;
        std::uint64_t chroma_rows = 0, chroma = 0;
        if (px.checked)
        {
            luma_match = have_ref && px.luma == ref_luma ? 1 : 0;
            for (int k = 0; k < n; ++k)
                if (seq.luma[k] == px.luma)
                {
                    same_as = k;
                    break;
                }
            chroma_match = 0;
            if (px.chroma_count > 0)
            {
                chroma_rows = px.chroma_rows[0];
                chroma = px.chroma[0];
            }
            for (int k = 0; k < px.chroma_count; ++k)
                if (have_ref && px.chroma[k] == ref_chroma)
                {
                    chroma_match = 1;
                    chroma_rows = px.chroma_rows[k];
                    chroma = px.chroma[k];
                    break;
                }
        }
        ++delivered;
        if (out.error)
            ++errors;
        if (!px.checked)
            ++unchecked;
        else if (luma_match == 1 && chroma_match == 1)
            ++matched;
        else
            ++mismatched;
        emitf(p, "vdec-probe seq pic pass=%d n=%d via=%s call=%d error=%u slot=%ld %ux%u pitch=%llu luma=%016llx "
                 "ref=%016llx match=%d chroma=%016llx ref=%016llx match=%d chroma_rows=%llu same_as_frame=%d "
                 "checked=%d delivered=%d",
              pass, expect, via, call, out.error, slot, out.width, out.height, static_cast<unsigned long long>(pitch),
              static_cast<unsigned long long>(px.luma), static_cast<unsigned long long>(ref_luma), luma_match,
              static_cast<unsigned long long>(chroma), static_cast<unsigned long long>(ref_chroma), chroma_match,
              static_cast<unsigned long long>(chroma_rows), same_as, px.checked ? 1 : 0, delivered);
        return true;
    };

    for (int i = 0; i < n && !failed; ++i)
    {
        // The access unit, into AU slot i % 3, read back.
        const AuSpan &a = seq.aus[i];
        std::uint8_t *const au = au_pool + static_cast<std::uint64_t>(i % kSlots) * kAuSlot;
        const std::uint8_t *const src = seq.bytes + a.offset;
        std::int64_t copy_rc = 0;
        std::snprintf(step, sizeof step, "copy_au#%d", i);
        g = guarded(step,
                    [&] {
                        std::memcpy(au, src, a.size);
                        return std::memcmp(au, src, a.size) == 0 ? 0 : 1;
                    },
                    &copy_rc);
        if (g == G::hung || g == G::no_guard)
            return fatal_stop(g, step);
        emitf(p, "vdec-probe seq copy pass=%d frame=%d au_slot=%d bytes=%u readback_equal=%d faulted=%d", pass, i,
              i % kSlots, a.size, g == G::ok && copy_rc == 0 ? 1 : 0, g == G::faulted ? 1 : 0);
        if (g != G::ok || copy_rc != 0)
        {
            failure = Outcome4::copy_failed;
            failed = true;
            std::snprintf(why, sizeof why, "copy frame=%d %s", i, g == G::faulted ? "faulted" : "readback");
            break;
        }

        InputData in{};
        in.size = sizeof in;
        in.au = au;
        in.au_size = a.size;
        in.pts = static_cast<std::uint64_t>(i);
        in.dts = UINT64_MAX;
        in.attached = 0;
        FrameBuffer fb{};
        fb.size = sizeof fb;
        fb.buffer = frames + static_cast<std::uint64_t>(fb_slot) * f16;
        fb.buffer_size = f16;
        OutputInfo out{};
        out.size = sizeof out;
        std::uint64_t t0 = 0, t1 = 0;
        if (i == 0)
            t_first_input = clock();
        std::snprintf(step, sizeof step, "decode#%d", i);
        g = guarded(step,
                    [&] {
                        t0 = clock();
                        const std::int32_t r = reinterpret_cast<DecodeFn>(fn[kDecode])(decoder, &in, &fb, &out);
                        t1 = clock();
                        return r;
                    },
                    &rc);
        if (g != G::ok)
            return fatal_stop(g, step);
        decode_us.push_back(t1 - t0);
        emitf(p, "vdec-probe seq decode pass=%d frame=%d rc=0x%08x valid=%u error=%u accepted=%u picture_count=%u "
                 "au_slot=%d fb_slot=%d au_size=%u pts=%d us=%llu delivered_before=%d",
              pass, i, static_cast<unsigned>(rc), out.valid, out.error, fb.accepted, out.picture_count, i % kSlots,
              fb_slot, a.size, i, static_cast<unsigned long long>(t1 - t0), delivered);
        if (rc != 0)
        {
            failure = Outcome4::decode_failed;
            std::snprintf(why, sizeof why, "decode_rc frame=%d", i);
            break; // an rc, not a fault: the end Flush still runs
        }
        if (out.valid)
        {
            if (first_pic_decode < 0 && first_pic_flush < 0)
            {
                first_pic_decode = i;
                t_first_picture = t1;
            }
            ++from_decode;
            PassEnd stop;
            if (!check_picture(out, "decode", i, &stop))
            {
                if (stop.outcome != Outcome4::skipped)
                    return stop;
                failure = Outcome4::pixel_read_faulted;
                failed = true;
                std::snprintf(why, sizeof why, "read frame=%d", delivered);
                break;
            }
        }
        if (fb.accepted)
            fb_slot = (fb_slot + 1) % kSlots;
    }

    int flush_calls = 0;
    const char *flush_end = "not_run";
    if (!failed)
    {
        const int bound = (n - delivered) + 1 > 1 ? (n - delivered) + 1 : 1;
        emitf(p, "vdec-probe seq flush_phase pass=%d decodes=%zu pictures_so_far=%d outstanding=%d max_calls=%d", pass,
              decode_us.size(), delivered, n - delivered, bound);
        flush_end = "bound";
        for (int j = 0; j < bound; ++j)
        {
            FrameBuffer fb{};
            fb.size = sizeof fb;
            fb.buffer = frames + static_cast<std::uint64_t>(fb_slot) * f16;
            fb.buffer_size = f16;
            OutputInfo out{};
            out.size = sizeof out;
            std::uint64_t t0 = 0, t1 = 0;
            std::snprintf(step, sizeof step, "flush#%d", j);
            g = guarded(step,
                        [&] {
                            t0 = clock();
                            const std::int32_t r = reinterpret_cast<FlushFn>(fn[kFlush])(decoder, &fb, &out);
                            t1 = clock();
                            return r;
                        },
                        &rc);
            if (g != G::ok)
                return fatal_stop(g, step);
            ++flush_calls;
            flush_us_sum += t1 - t0;
            emitf(p, "vdec-probe seq flush pass=%d call=%d rc=0x%08x valid=%u error=%u accepted=%u picture_count=%u "
                     "fb_slot=%d us=%llu delivered_before=%d",
                  pass, j, static_cast<unsigned>(rc), out.valid, out.error, fb.accepted, out.picture_count, fb_slot,
                  static_cast<unsigned long long>(t1 - t0), delivered);
            if (rc != 0)
            {
                if (failure == Outcome4::sequence_ok)
                {
                    failure = Outcome4::decode_failed;
                    std::snprintf(why, sizeof why, "flush_rc call=%d", j);
                }
                flush_end = "rc";
                break;
            }
            if (!out.valid)
            {
                flush_end = "drained";
                break;
            }
            if (first_pic_decode < 0 && first_pic_flush < 0)
            {
                first_pic_flush = j;
                t_first_picture = t1;
            }
            ++from_flush;
            PassEnd stop;
            if (!check_picture(out, "flush", j, &stop))
            {
                if (stop.outcome != Outcome4::skipped)
                    return stop;
                failure = Outcome4::pixel_read_faulted;
                std::snprintf(why, sizeof why, "read frame=%d", delivered);
                flush_end = "read_fault";
                break;
            }
            if (fb.accepted)
                fb_slot = (fb_slot + 1) % kSlots;
        }
    }
    const std::uint64_t t_end = clock();

    // ---- The numbers ----
    const Stats d = stats(decode_us);
    char first[48];
    if (first_pic_decode >= 0)
        std::snprintf(first, sizeof first, "decode#%d", first_pic_decode);
    else if (first_pic_flush >= 0)
        std::snprintf(first, sizeof first, "flush#%d", first_pic_flush);
    else
        std::snprintf(first, sizeof first, "none");
    emitf(p, "vdec-probe seq timing pass=%d decode_calls=%zu decode_us min=%llu median=%llu max=%llu sum=%llu "
             "flush_calls=%d flush_us_sum=%llu first_input_to_first_picture_us=%lld first_picture_from=%s "
             "wall_us=%llu (wall: first Decode to the end of the Flush phase, with the fsync'd log lines, AU copies "
             "and pixel hashes in it)",
          pass, decode_us.size(), static_cast<unsigned long long>(d.min), static_cast<unsigned long long>(d.median),
          static_cast<unsigned long long>(d.max), static_cast<unsigned long long>(d.sum), flush_calls,
          static_cast<unsigned long long>(flush_us_sum),
          t_first_picture ? static_cast<long long>(t_first_picture - t_first_input) : -1LL, first,
          static_cast<unsigned long long>(t_first_input ? t_end - t_first_input : 0));
    emitf(p, "vdec-probe seq summary pass=%d stream=%s %dx%d inputs=%d pictures=%d from_decode=%d from_flush=%d "
             "flush_end=%s matched=%d mismatched=%d unchecked=%d errors=%d steady_state_without_flush=%s",
          pass, seq.name, seq.width, seq.height, n, delivered, from_decode, from_flush, flush_end, matched, mismatched,
          unchecked, errors, steady_state_verdict(n, from_decode));

    Outcome4 result = failure;
    if (result == Outcome4::sequence_ok)
    {
        if (delivered == 0)
            result = Outcome4::no_picture;
        else if (errors > 0)
            result = Outcome4::picture_error;
        else if (delivered < n)
            result = Outcome4::sequence_incomplete;
        else if (mismatched > 0 || unchecked > 0 || delivered != n)
            result = Outcome4::sequence_mismatch;
    }

    // ---- 6. Teardown ----
    return finish(result, why[0] ? why : nullptr);
}
} // namespace detail4

// Stage 4: the passes in order, each a full stage-3 style run; a pass runs only after a clean one.
inline Stage4Result run_stage4(Stage3Platform &p, const char *build, const PassPlan *plans = kStage4Plans,
                               int count = kStage4PassCount, ClockUs clock = monotonic_us)
{
    using detail3::emitf;
    Stage4Result result;
    const unsigned marker = p.run_marker();
    const int pid0 = p.pid();
    const std::string identity = p.identity();
    if (count > kStage4PassCount)
        count = kStage4PassCount;
    emitf(p, "vdec-probe start stage=4 build=%s passes=%d marker=%08x", build && *build ? build : "unknown", count,
          marker);
    emitf(p, "vdec-probe ctx where=start pid=%d tid=0x%llx %s marker=%08x", pid0, p.thread_id(), identity.c_str(),
          marker);
    bool go = true;
    for (int k = 0; k < count; ++k)
    {
        if (!go)
        {
            emitf(p, "vdec-probe pass=%d skipped: pass %d did not end with a clean teardown", k + 1, k);
            continue;
        }
        const detail4::PassEnd e = detail4::run_pass(p, k + 1, plans[k], marker, pid0, clock);
        result.pass[k] = e.outcome;
        ++result.passes_run;
        go = e.clean;
    }
    emitf(p, "vdec-probe stage4 end pass1=%s pass2=%s pid=%d marker=%08x", outcome_name(result.pass[0]),
          outcome_name(result.pass[1]), p.pid(), marker);
    return result;
}

} // namespace hui::vdec
