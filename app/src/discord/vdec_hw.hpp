// ps5-discord - The hardware H.264 decoder for received video (prefs video_hwdec, deliverables-33).
// SPDX-License-Identifier: AGPL-3.0-or-later
//
// libSceVideodec2 works only in the registered title's own process (the app); the core cannot use
// it. With video_hwdec on, the core forwards the decrypted access units of the one user the app
// subscribes to (GET /api/video_au, src/video_au.h) and the app decodes them here.
//
// Three parts, all pure (the system comes in through Stage3Platform; tests/vdec_hw.cpp runs them):
//  - HwBackend: what the feeder needs from a decoder (open for a size, decode one unit, flush,
//    reset, close). The host test drives the feeder with a fake one.
//  - HwDecoder: the real backend. Its call sequence is the one stage 4 proved on the console
//    (vdec_probe4.hpp, ovl32): the app's own libSceVideodec2 handle with all nine functions verified
//    in its text, the compute queue, AVC High 5.1 with dpb 4 and pipeline depth 1, the 16K-rounded
//    allocations with the same protections, CreateDecoder + Reset, 3 AU slots and 3 frame slots, the
//    frame slot advancing only on FrameBuffer.accepted, NO Flush between units (the first Decode
//    returns no picture, every later one returns the previous unit's picture), and the strict
//    reverse teardown. Differences from the probe: the AU slots are VFWD_MAX_AU (4 MiB) instead of
//    8 MiB, nothing is logged per call, and the library calls run under the fault guard without a
//    hang watch (a watch thread per Decode would cost a thread a frame); open and teardown keep the
//    hang watch. A fault (or hang) leaves the decoder dead: nothing more is called or freed, and
//    the caller falls back to the core's software path.
//  - HwFeeder: forwarded records in, pictures out. It applies vfwd_follow (gaps, restarts,
//    duplicates, end of stream), opens the decoder for the stream's size (1280x720 or 1920x1088
//    config), reopens it for a larger stream, drains it (Flush until empty) before a reset or at the
//    end, and pairs every picture with the unit it came from (the decoder's one-unit delay) so the
//    latency from the core's forward to the picture is known.
#pragma once

#include "discord/vdec_guard.hpp"
#include "discord/vdec_probe.hpp"
#include "discord/vdec_probe2.hpp"
#include "discord/vdec_probe3.hpp"

#include "../../../src/video_au.h"

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace hui::vdec
{

inline std::uint64_t hw_now_us()
{
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t); // the clock the core stamps at_us with (one kernel, one clock)
    return static_cast<std::uint64_t>(t.tv_sec) * 1000000ull + static_cast<std::uint64_t>(t.tv_nsec) / 1000ull;
}

// A decoded picture, valid until the next decode/flush/reset/close of its decoder.
struct HwPicture
{
    const std::uint8_t *y = nullptr;  // luma, height rows of pitch bytes
    const std::uint8_t *uv = nullptr; // interleaved CbCr, height / 2 rows of pitch bytes, right after the coded rows
    unsigned width = 0, height = 0;   // as the decoder reports them (coded: 320x192 for a 320x180 stream)
    unsigned pitch = 0;
    bool error = false;
};

inline constexpr int kHwDead = -1000;    // a fault or a hang: the decoder may not be used again
inline constexpr int kHwTooBig = -1001;  // the unit does not fit an AU slot (or is empty)
inline constexpr int kHwBadPicture = -1002; // a picture outside the frame slot it was given
inline constexpr int kHwNotOpen = -1003;

// Every direct region of the live decoder (compute, gpu, cpu_gpu, frame pool, AU pool) is mapped 0x33
// (CPU r/w + GPU all): the frame pool is READ by the CPU (fill_frame), and 0x33 is what the one
// console-proven public player (EVO-PLAYER-PS5, GPL-3.0) ships for all five. Stage 4 (ovl32) ran gpu
// and frames at 0x32 (kProtGpuFrame): 0x33 is a superset, still to be confirmed on the console
// ("hwdec open ... rc=0" then pictures). The flexible cpu workspace stays 0x03.
inline constexpr int kProtHwDirect = 0x33;
static_assert(kProtCpuGpu == kProtHwDirect && kProtAuPool == kProtHwDirect, "one protection for every direct region");
inline constexpr int kHwDrainMax = 64; // Flush calls in one drain, at most (pipeline depth 1 needs 1-2)

class HwBackend
{
  public:
    virtual ~HwBackend() = default;
    // A decoder for pictures up to max_w x max_h. 0, or an error with *why.
    virtual int open(unsigned max_w, unsigned max_h, std::string *why) = 0;
    virtual bool is_open() const = 0;
    virtual unsigned max_w() const = 0;
    virtual unsigned max_h() const = 0;
    // One access unit. 1: a picture in *pic (the previous unit's); 0: none yet; < 0: an error
    // (the library's rc, or kHw*). kHwDead: never call it again.
    virtual int decode(const std::uint8_t *au, std::size_t n, std::uint64_t pts, HwPicture *pic) = 0;
    // One held picture: 1 with *pic, 0 drained, < 0 an error.
    virtual int flush(HwPicture *pic) = 0;
    virtual int reset() = 0;
    virtual void close() = 0;
    virtual bool dead() const = 0;
    virtual std::uint64_t direct_bytes() const = 0;
    virtual std::uint64_t flexible_bytes() const = 0;
    // The cheap startup check (no allocation, no decoder): 0 sound, else an error with *why. A
    // backend without one has nothing to check.
    virtual int probe(std::string *why)
    {
        (void)why;
        return 0;
    }
};

// The decoder config for a stream of w x h: 1280x720 when it fits (52.6 MiB on the console in
// stage 4, with 8 MiB AU slots), else 1920x1088 (83 MiB). 0x0 (no size known): 1920x1088. Portrait
// and larger streams are refused (not proven): false.
inline bool hw_config_for(unsigned w, unsigned h, unsigned *mw, unsigned *mh)
{
    if (!w || !h)
        w = 1920, h = 1088;
    if (h > w)
        return false;
    if (w <= 1280 && h <= 720)
    {
        *mw = 1280, *mh = 720;
        return true;
    }
    if (w <= 1920 && h <= 1088)
    {
        *mw = 1920, *mh = 1088;
        return true;
    }
    return false;
}

// ---- the real decoder -------------------------------------------------------------------------
class HwDecoder final : public HwBackend
{
  public:
    static constexpr std::uint64_t kAuSlotBytes = VFWD_MAX_AU; // 16K-aligned already (4 MiB)

    explicit HwDecoder(Stage3Platform &p) : p_(p) {}
    explicit HwDecoder(std::unique_ptr<Stage3Platform> owned) : owned_(std::move(owned)), p_(*owned_) {}
    ~HwDecoder() override { close(); }
    HwDecoder(const HwDecoder &) = delete;
    HwDecoder &operator=(const HwDecoder &) = delete;

    bool is_open() const override { return have_decoder_ && !dead_; }
    unsigned max_w() const override { return max_w_; }
    unsigned max_h() const override { return max_h_; }
    bool dead() const override { return dead_; }
    std::uint64_t direct_bytes() const override
    {
        std::uint64_t t = 0;
        for (const Region &r : regions_)
            if (r.allocated && !r.flexible)
                t += r.size;
        return t;
    }
    std::uint64_t flexible_bytes() const override
    {
        return regions_[kRCpu].mapped ? regions_[kRCpu].size : 0;
    }
    std::uint64_t last_call_us() const { return last_us_; }

    int open(unsigned max_w, unsigned max_h, std::string *why) override
    {
        if (dead_)
            return fail(why, "dead", kHwDead);
        if (have_decoder_ || alloc_count_ || have_queue_)
            close();
        if (dead_)
            return fail(why, "close failed", kHwDead);
        const std::uint64_t t0 = hw_now_us();
        // Each bring-up stage is logged BEFORE it is entered: a wrong config can fault the process
        // instead of returning an error, and the last "step=" line then names the stage.
        emitf("hwdec open step=begin max=%ux%u", max_w, max_h);
        if (!loaded_)
        {
            emitf("hwdec open step=sysmodule");
            const int rc = p_.load_sysmodule(kSysmoduleVideodec2);
            if (rc != 0)
                return fail(why, "sysmodule load", rc);
            loaded_ = true;
        }
        if (!resolved_)
            emitf("hwdec open step=resolve");
        if (!resolved_ && !resolve(why))
            return kHwNotOpen;
        std::int64_t rc = 0;
        emitf("hwdec open step=query_compute");
        // compute queue
        ComputeMemoryInfo cm{};
        cm.size = sizeof cm;
        if (!call("query_compute", true, [&] { return fn<QueryComputeFn>(kQueryCompute)(&cm); }, &rc))
            return fail(why, "query_compute faulted", kHwDead);
        if (rc != 0 || cm.cpu_gpu_size == 0 || cm.cpu_gpu_size > kSaneLimit)
            return undo(why, "query_compute", static_cast<int>(rc ? rc : -1));
        if (!allocate(kRCompute, false, align16k(cm.cpu_gpu_size), kProtHwDirect))
            return undo(why, "alloc compute", -1);
        cm.cpu_gpu_size = regions_[kRCompute].size;
        cm.cpu_gpu = regions_[kRCompute].addr;
        emitf("hwdec open step=alloc_queue compute=%llu", static_cast<unsigned long long>(cm.cpu_gpu_size));
        ComputeConfigInfo cc{};
        cc.size = sizeof cc;
        if (!call("alloc_queue", true, [&] { return fn<AllocateQueueFn>(kAllocQueue)(&cc, &cm, &queue_); }, &rc))
            return fail(why, "alloc_queue faulted", kHwDead);
        if (rc != 0)
            return undo(why, "alloc_queue", static_cast<int>(rc));
        have_queue_ = true;
        // decoder
        DecoderConfigInfo config{};
        config.size = sizeof config;
        config.resource_type = 1;
        config.codec_type = 1;
        config.profile = 100;
        config.max_level = 51;
        config.max_width = static_cast<std::int32_t>(max_w);
        config.max_height = static_cast<std::int32_t>(max_h);
        config.max_dpb_frames = 4;
        config.pipeline_depth = 1;
        config.compute_queue = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(queue_));
        config.cpu_affinity = 0x3F;
        config.cpu_priority = 700;
        config.optimize_progressive = 1;
        DecoderMemoryInfo mem{};
        mem.size = sizeof mem;
        emitf("hwdec open step=query_decoder codec=%d profile=%d level=%d", config.codec_type, config.profile,
              config.max_level);
        if (!call("query_decoder", true, [&] { return fn<QueryDecoderFn>(kQueryDecoder)(&config, &mem); }, &rc))
            return fail(why, "query_decoder faulted", kHwDead);
        if (rc != 0 || !mem.cpu_size || mem.cpu_size > kSaneLimit || !mem.gpu_size || mem.gpu_size > kSaneLimit ||
            mem.cpu_gpu_size > kSaneLimit || !mem.max_frame_size || mem.max_frame_size > kSaneLimit ||
            mem.frame_alignment > kAlign16K)
            return undo(why, "query_decoder", static_cast<int>(rc ? rc : -1));
        f16_ = align16k(mem.max_frame_size);
        emitf("hwdec open step=allocate cpu=%llu gpu=%llu cpu_gpu=%llu max_frame=%llu align=%llu",
              static_cast<unsigned long long>(mem.cpu_size), static_cast<unsigned long long>(mem.gpu_size),
              static_cast<unsigned long long>(mem.cpu_gpu_size), static_cast<unsigned long long>(mem.max_frame_size),
              static_cast<unsigned long long>(mem.frame_alignment));
        const std::uint64_t cg16 = align16k(mem.cpu_gpu_size);
        if (!allocate(kRCpu, true, align16k(mem.cpu_size), kProtFlexible) ||
            !allocate(kRGpu, false, align16k(mem.gpu_size), kProtHwDirect) ||
            (cg16 && !allocate(kRCpuGpu, false, cg16, kProtHwDirect)) ||
            !allocate(kRFrames, false, f16_ * kSlots, kProtHwDirect) ||
            !allocate(kRAu, false, kAuSlotBytes * kSlots, kProtHwDirect))
            return dead_ ? fail(why, "allocation faulted", kHwDead) : undo(why, "allocation", -1);
        mem.cpu = regions_[kRCpu].addr;
        mem.gpu = regions_[kRGpu].addr;
        mem.gpu_size = regions_[kRGpu].size;
        if (cg16)
        {
            mem.cpu_gpu = regions_[kRCpuGpu].addr;
            mem.cpu_gpu_size = cg16;
        }
        emitf("hwdec open step=create_decoder");
        if (!call("create_decoder", true, [&] { return fn<CreateDecoderFn>(kCreate)(&config, &mem, &decoder_); },
                  &rc))
            return fail(why, "create_decoder faulted", kHwDead);
        if (rc != 0)
            return undo(why, "create_decoder", static_cast<int>(rc));
        have_decoder_ = true;
        emitf("hwdec open step=reset");
        if (!call("reset", true, [&] { return fn<ResetFn>(kReset)(decoder_); }, &rc))
            return fail(why, "reset faulted", kHwDead);
        if (rc != 0)
            return undo(why, "reset", static_cast<int>(rc));
        frames_ = static_cast<std::uint8_t *>(regions_[kRFrames].addr);
        au_pool_ = static_cast<std::uint8_t *>(regions_[kRAu].addr);
        fb_slot_ = 0;
        au_next_ = 0;
        max_w_ = max_w;
        max_h_ = max_h;
        emitf("hwdec open max=%ux%u rc=0 direct=%llu (%.1f MiB) flexible=%llu (%.1f MiB) frame_slot=%llu au_slot=%llu "
              "cpu=%llu gpu=%llu cpu_gpu=%llu compute=%llu us=%llu",
              max_w, max_h, static_cast<unsigned long long>(direct_bytes()), direct_bytes() / 1048576.0,
              static_cast<unsigned long long>(flexible_bytes()), flexible_bytes() / 1048576.0,
              static_cast<unsigned long long>(f16_), static_cast<unsigned long long>(kAuSlotBytes),
              static_cast<unsigned long long>(mem.cpu_size), static_cast<unsigned long long>(mem.gpu_size),
              static_cast<unsigned long long>(mem.cpu_gpu_size), static_cast<unsigned long long>(cm.cpu_gpu_size),
              static_cast<unsigned long long>(hw_now_us() - t0));
        return 0;
    }

    int decode(const std::uint8_t *au, std::size_t n, std::uint64_t pts, HwPicture *pic) override
    {
        if (dead_)
            return kHwDead;
        if (!have_decoder_)
            return kHwNotOpen;
        if (!n || n > kAuSlotBytes)
            return kHwTooBig;
        std::uint8_t *const slot = au_pool_ + (au_next_++ % kSlots) * kAuSlotBytes;
        std::memcpy(slot, au, n);
        InputData in{};
        in.size = sizeof in;
        in.au = slot;
        in.au_size = n;
        in.pts = pts;
        in.dts = UINT64_MAX;
        in.attached = 0;
        return run(false, &in, pic);
    }

    int flush(HwPicture *pic) override
    {
        if (dead_)
            return kHwDead;
        if (!have_decoder_)
            return kHwNotOpen;
        return run(true, nullptr, pic);
    }

    int reset() override
    {
        if (dead_)
            return kHwDead;
        if (!have_decoder_)
            return kHwNotOpen;
        std::int64_t rc = 0;
        if (!call("reset", false, [&] { return fn<ResetFn>(kReset)(decoder_); }, &rc))
            return kHwDead;
        fb_slot_ = 0;
        return static_cast<int>(rc);
    }

    // The strict reverse teardown (stage 3/4's). A step that fails keeps what depends on it; a fault
    // or hang stops it (dead). The sysmodule stays loaded while the process may decode again.
    void close() override
    {
        if (dead_)
            return; // the library's state is unknown: nothing more is called (the app's exit returns it)
        std::int64_t rc = 0;
        bool decoder_gone = true, queue_gone = true;
        const bool had = have_decoder_ || have_queue_ || alloc_count_;
        if (have_decoder_)
        {
            if (!call("delete_decoder", true, [&] { return fn<DeleteDecoderFn>(kDelete)(decoder_); }, &rc))
                return;
            decoder_gone = rc == 0;
            have_decoder_ = !decoder_gone;
        }
        for (int k = alloc_count_ - 1; k >= 0; --k)
            if (alloc_order_[k] != kRCompute && decoder_gone && !release(alloc_order_[k]))
                return;
        if (have_queue_ && decoder_gone)
        {
            if (!call("release_queue", true, [&] { return fn<ReleaseQueueFn>(kReleaseQueue)(queue_); }, &rc))
                return;
            queue_gone = rc == 0;
            have_queue_ = !queue_gone;
        }
        if (queue_gone && decoder_gone && regions_[kRCompute].allocated && !release(kRCompute))
            return;
        int left = 0;
        for (int k = 0; k < alloc_count_; ++k)
            if (regions_[alloc_order_[k]].allocated || regions_[alloc_order_[k]].mapped)
                alloc_order_[left++] = alloc_order_[k];
        alloc_count_ = left;
        frames_ = au_pool_ = nullptr;
        if (had)
            emitf("hwdec close clean=%d held_regions=%d", !have_decoder_ && !have_queue_ && !alloc_count_ ? 1 : 0,
                  alloc_count_);
    }

    // The cheap startup probe: the sysmodule loads and all nine calls resolve inside the app's own
    // libSceVideodec2 text. Nothing is allocated and no decoder is created. 0, or an error with *why.
    int probe(std::string *why) override
    {
        if (dead_)
            return fail(why, "dead", kHwDead);
        if (!loaded_)
        {
            emitf("hwdec probe step=sysmodule");
            const int rc = p_.load_sysmodule(kSysmoduleVideodec2);
            if (rc != 0)
                return fail(why, "sysmodule load", rc);
            loaded_ = true;
        }
        if (!resolved_)
            emitf("hwdec probe step=resolve");
        if (!resolved_ && !resolve(why))
            return kHwNotOpen;
        return 0;
    }

    // The sysmodule, after close (the app's exit does it otherwise).
    void unload()
    {
        close();
        if (!dead_ && loaded_ && !have_decoder_ && !have_queue_ && !alloc_count_)
        {
            p_.unload_sysmodule(kSysmoduleVideodec2);
            loaded_ = false;
            resolved_ = false;
        }
    }

  private:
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
    struct Region
    {
        void *addr = nullptr;
        std::int64_t phys = 0;
        std::uint64_t size = 0;
        bool flexible = false, allocated = false, mapped = false;
    };

    template <typename F>
    F fn(std::size_t i) const
    {
        return reinterpret_cast<F>(fn_[i]);
    }

    void emitf(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        char line[512];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(line, sizeof line, fmt, ap);
        va_end(ap);
        p_.emit(line);
    }

    int fail(std::string *why, const char *what, int rc)
    {
        if (why)
        {
            char b[96];
            std::snprintf(b, sizeof b, "%s rc=0x%08x", what, static_cast<unsigned>(rc));
            *why = b;
        }
        emitf("hwdec open failed: %s rc=0x%08x%s", what, static_cast<unsigned>(rc), dead_ ? " (dead)" : "");
        return rc < 0 ? rc : kHwNotOpen;
    }
    // A failure that left the library working: give back what was taken, then fail.
    int undo(std::string *why, const char *what, int rc)
    {
        close();
        return fail(why, what, rc);
    }

    static void on_hang(void *ctx, long ms)
    {
        static_cast<HwDecoder *>(ctx)->emitf("hwdec call hung for %ld ms: the decoder is dead", ms);
    }

    // One library call under the fault guard (watch: also the hang watch). false: faulted or hung
    // (dead), nothing more may be called.
    template <typename F>
    bool call(const char *step, bool watch, F &&body, std::int64_t *rc)
    {
        auto local = [&]() -> std::int64_t { return static_cast<std::int64_t>(body()); };
        const guard::Result r = guard::call(local, watch ? p_.call_timeout_ms() : 0, &HwDecoder::on_hang, this);
        if (r.kind == guard::Result::Kind::returned && !r.timed_out)
        {
            *rc = r.rc;
            return true;
        }
        dead_ = true;
        emitf("hwdec step=%s %s sig=%d addr=0x%llx: the decoder is dead, nothing more is called", step,
              r.kind == guard::Result::Kind::faulted ? "faulted" : r.kind == guard::Result::Kind::no_guard ? "unguarded" : "hung",
              r.sig, static_cast<unsigned long long>(r.fault_addr));
        return false;
    }

    bool resolve(std::string *why)
    {
        int own = -1;
        ModuleView view;
        auto consider = [&](int handle) {
            ModuleView v;
            if (own < 0 && p_.module_info(handle, &v) == 0 && is_videodec2_name(v.name) && v.count > 0)
            {
                own = handle;
                view = v;
            }
        };
        int sys_handle = -1;
        if (p_.sysmodule_handle(kSysmoduleVideodec2, &sys_handle) == 0 && sys_handle >= 0)
            consider(sys_handle);
        if (own < 0)
        {
            std::vector<int> list;
            p_.module_list(&list);
            for (int h : list)
                consider(h);
        }
        if (own < 0)
        {
            std::string path;
            const int h = p_.open_library(&path);
            if (h >= 0)
                consider(h);
        }
        if (own < 0)
        {
            fail(why, "no own libSceVideodec2 handle", kHwNotOpen);
            return false;
        }
        for (std::size_t i = 0; i < kSymbolCount3; ++i)
        {
            void *local = nullptr;
            const bool by_dlsym = p_.dlsym(own, kSymbols3[i], &local) == 0 && local;
            const std::uintptr_t addr =
                by_dlsym ? reinterpret_cast<std::uintptr_t>(local) : p_.core_dlsym(kLibrary, kSymbols3[i]);
            if (!addr || text_segment_of(view, addr) < 0)
            {
                char b[96];
                std::snprintf(b, sizeof b, "%s not in the own module's text", kSymbols3[i]);
                fail(why, b, kHwNotOpen);
                return false;
            }
            fn_[i] = reinterpret_cast<void *>(addr);
        }
        resolved_ = true;
        emitf("hwdec resolved own_handle=0x%x calls=%zu", static_cast<unsigned>(own), kSymbolCount3);
        return true;
    }

    bool allocate(RegionId id, bool flexible, std::uint64_t size, int prot)
    {
        Region &r = regions_[id];
        r = Region{};
        r.size = size;
        r.flexible = flexible;
        std::int64_t rc = 0;
        if (flexible)
        {
            if (!call("map_flexible", true, [&] { return p_.map_flexible(&r.addr, size, prot, kFlexibleName); }, &rc))
                return false;
            if (rc != 0 || !r.addr)
                return false;
            r.mapped = true;
            r.allocated = true; // counted as held: released by unmap alone
            alloc_order_[alloc_count_++] = id;
            return true;
        }
        if (!call("alloc_direct", true, [&] { return p_.allocate_direct(size, kAlign16K, kDirectMemoryType, &r.phys); },
                  &rc))
            return false;
        if (rc != 0)
            return false;
        r.allocated = true;
        alloc_order_[alloc_count_++] = id;
        if (!call("map_direct", true, [&] { return p_.map_direct(&r.addr, size, prot, r.phys, kAlign16K); }, &rc))
            return false;
        if (rc != 0 || !r.addr)
            return false;
        r.mapped = true;
        return true;
    }

    // Unmap (and release a direct region). false: a fault or hang stopped the teardown.
    bool release(int id)
    {
        Region &r = regions_[id];
        std::int64_t rc = 0;
        if (r.mapped)
        {
            if (!call("unmap", true, [&] { return p_.unmap(r.addr, r.size); }, &rc))
                return false;
            r.mapped = rc != 0;
            if (r.flexible && !r.mapped)
                r.allocated = false;
        }
        if (r.allocated && !r.flexible && !r.mapped)
        {
            if (!call("release_direct", true, [&] { return p_.release_direct(r.phys, r.size); }, &rc))
                return false;
            r.allocated = rc != 0;
        }
        if (!r.allocated && !r.mapped)
            r.addr = nullptr;
        return true;
    }

    // Decode (in) or Flush (flush) into the current frame slot.
    int run(bool flush, InputData *in, HwPicture *pic)
    {
        FrameBuffer fb{};
        fb.size = sizeof fb;
        fb.buffer = frames_ + static_cast<std::uint64_t>(fb_slot_) * f16_;
        fb.buffer_size = f16_;
        OutputInfo out{};
        out.size = sizeof out;
        std::int64_t rc = 0;
        std::uint64_t t0 = 0, t1 = 0;
        const bool ok = flush ? call("flush", false,
                                     [&] {
                                         t0 = hw_now_us();
                                         const std::int32_t r = fn<FlushFn>(kFlush)(decoder_, &fb, &out);
                                         t1 = hw_now_us();
                                         return r;
                                     },
                                     &rc)
                              : call("decode", false,
                                     [&] {
                                         t0 = hw_now_us();
                                         const std::int32_t r = fn<DecodeFn>(kDecode)(decoder_, in, &fb, &out);
                                         t1 = hw_now_us();
                                         return r;
                                     },
                                     &rc);
        if (!ok)
            return kHwDead;
        last_us_ = t1 - t0;
        if (fb.accepted)
            fb_slot_ = (fb_slot_ + 1) % kSlots;
        if (rc != 0)
            return static_cast<int>(rc) < 0 ? static_cast<int>(rc) : kHwBadPicture;
        if (!out.valid)
            return 0;
        const auto *const buf = static_cast<const std::uint8_t *>(out.buffer);
        const std::uint8_t *const pool_end = frames_ + kSlots * f16_;
        const std::uint64_t pitch = out.pitch_bytes ? out.pitch_bytes : out.pitch;
        if (!buf || buf < frames_ || buf >= pool_end || !out.width || !out.height || pitch < out.width)
            return kHwBadPicture;
        const std::uint64_t slot_end = (static_cast<std::uint64_t>(buf - frames_) / f16_ + 1) * f16_;
        const std::uint64_t room = slot_end - static_cast<std::uint64_t>(buf - frames_);
        if (pitch * out.height + pitch * ((out.height + 1) / 2) > room)
            return kHwBadPicture;
        pic->y = buf;
        pic->uv = buf + pitch * out.height;
        pic->width = out.width;
        pic->height = out.height;
        pic->pitch = static_cast<unsigned>(pitch);
        pic->error = out.error != 0;
        return 1;
    }

    std::unique_ptr<Stage3Platform> owned_;
    Stage3Platform &p_;
    void *fn_[kSymbolCount3] = {};
    bool loaded_ = false, resolved_ = false, dead_ = false;
    Region regions_[kRegionCount];
    int alloc_order_[kRegionCount] = {};
    int alloc_count_ = 0;
    void *queue_ = nullptr;
    bool have_queue_ = false;
    void *decoder_ = nullptr;
    bool have_decoder_ = false;
    std::uint64_t f16_ = 0;
    std::uint8_t *frames_ = nullptr, *au_pool_ = nullptr;
    int fb_slot_ = 0;
    std::uint64_t au_next_ = 0;
    unsigned max_w_ = 0, max_h_ = 0;
    std::uint64_t last_us_ = 0;
};

// ---- the feeder ---------------------------------------------------------------------------------
// The unit a picture came from.
struct HwFrameMeta
{
    std::uint64_t seq = 0, at_us = 0;
    std::uint32_t rtp_ts = 0;
    unsigned width = 0, height = 0; // the stream's visible size (its last keyframe's SPS), 0 unknown
};

struct HwFeedStats
{
    unsigned records = 0, decodes = 0, pictures = 0, from_flush = 0, picture_errors = 0;
    unsigned decode_errors = 0, too_big = 0, opens = 0, reopens = 0, resets = 0, drains = 0;
    int last_error = 0; // the last decode error's rc (the library's, or kHw*)
    std::uint64_t decode_us_sum = 0;
    unsigned decode_us_max = 0;
    std::vector<unsigned> decode_us; // since the last take_window()
};

class HwFeeder
{
  public:
    using Sink = std::function<void(const HwPicture &, const HwFrameMeta &)>;
    using Clock = std::uint64_t (*)();

    explicit HwFeeder(HwBackend &b, Clock clock = hw_now_us) : b_(b), clock_(clock) { vfwd_follow_init(&follow_); }

    // One record (h, then h.au_len bytes at au). Pictures go to sink as they come out.
    void feed(const vfwd_hdr &h, const std::uint8_t *au, const Sink &sink)
    {
        if (failed_)
            return;
        ++stats_.records;
        const int act = vfwd_follow_next(&follow_, &h);
        if (act & (VFWD_DO_RESET | VFWD_DO_FLUSH))
        {
            if (b_.is_open())
            {
                drain(sink);
                // A new stream: recreate (close, then CreateDecoder + Reset at its first keyframe), never
                // a mid-stream Reset, which can wedge the decoder (EVO-PLAYER-PS5's finding on 4K).
                if ((act & VFWD_DO_RESET) && !failed_)
                {
                    ++stats_.resets;
                    b_.close();
                    ++stats_.reopens;
                }
            }
            pending_.clear();
        }
        if (!(act & VFWD_DO_DECODE))
        {
            want_key_ = want_key_ || follow_.need_key;
            return;
        }
        if ((h.flags & VFWD_FLAG_KEY) && h.width && h.height)
        {
            vis_w_ = h.width;
            vis_h_ = h.height;
        }
        unsigned mw = 0, mh = 0;
        if (!hw_config_for(vis_w_, vis_h_, &mw, &mh))
            return set_failed("stream size not supported in hardware");
        if (!b_.is_open() || mw > b_.max_w() || mh > b_.max_h())
        {
            if (b_.is_open())
            {
                drain(sink);
                b_.close();
                ++stats_.reopens;
            }
            std::string why;
            if (b_.open(mw, mh, &why) != 0)
                return set_failed(b_.dead() ? "decoder dead at open" : "decoder open failed");
            ++stats_.opens;
            pending_.clear();
        }
        HwPicture pic;
        const std::uint64_t t0 = clock_();
        const int rc = b_.decode(au, h.au_len, h.seq, &pic);
        const unsigned us = static_cast<unsigned>(clock_() - t0);
        ++stats_.decodes;
        stats_.decode_us_sum += us;
        stats_.decode_us_max = std::max(stats_.decode_us_max, us);
        stats_.decode_us.push_back(us);
        if (rc == kHwDead)
            return set_failed("decode faulted");
        if (rc < 0)
        {
            ++stats_.decode_errors;
            stats_.last_error = rc;
            stats_.too_big += rc == kHwTooBig;
            follow_.need_key = 1; // the reference chain is broken: wait for the next keyframe
            want_key_ = true;
            pending_.clear();
            return;
        }
        pending_.push_back({h.seq, h.at_us, h.rtp_ts, vis_w_, vis_h_});
        if (pending_.size() > 8) // the decoder dropped pictures: keep the pairing bounded
            pending_.pop_front();
        if (rc == 1)
            deliver(pic, false, sink);
    }

    // End of stream (or before closing): every held picture out, then the decoder is empty.
    void drain(const Sink &sink)
    {
        if (failed_ || !b_.is_open())
            return;
        ++stats_.drains;
        for (int i = 0; i < kHwDrainMax; ++i) // pipeline depth 1: one picture, then empty; bounded anyway
        {
            HwPicture pic;
            const int rc = b_.flush(&pic);
            if (rc == kHwDead)
                return set_failed("flush faulted");
            if (rc != 1)
                break;
            deliver(pic, true, sink);
        }
        pending_.clear();
    }

    void close()
    {
        b_.close();
        pending_.clear();
    }

    bool failed() const { return failed_; }
    const char *fail_reason() const { return fail_reason_; }
    // true once after units were skipped for want of a keyframe: the next GET carries need_key=1.
    bool take_want_key()
    {
        const bool w = want_key_;
        want_key_ = false;
        return w;
    }
    const HwFeedStats &stats() const { return stats_; }
    HwFeedStats &stats() { return stats_; }
    const vfwd_follow &follow() const { return follow_; }

  private:
    void deliver(const HwPicture &pic, bool from_flush, const Sink &sink)
    {
        HwFrameMeta m;
        if (!pending_.empty())
        {
            m = pending_.front();
            pending_.pop_front();
        }
        if (pic.error)
        {
            ++stats_.picture_errors;
            return;
        }
        ++stats_.pictures;
        stats_.from_flush += from_flush ? 1u : 0u;
        if (sink)
            sink(pic, m);
    }
    void set_failed(const char *why)
    {
        failed_ = true;
        fail_reason_ = why;
        pending_.clear();
    }

    HwBackend &b_;
    Clock clock_;
    vfwd_follow follow_{};
    std::deque<HwFrameMeta> pending_;
    unsigned vis_w_ = 0, vis_h_ = 0;
    bool failed_ = false, want_key_ = false;
    const char *fail_reason_ = "";
    HwFeedStats stats_;
};

} // namespace hui::vdec
