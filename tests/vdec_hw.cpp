// SPDX-License-Identifier: AGPL-3.0-or-later
// Host test for the app's hardware decode path (app/src/discord/vdec_hw.hpp, deliverables-33):
//  A. HwFeeder with a fake pipeline-depth-1 backend: first Decode gives no picture, each later one the
//     previous unit's, the end-of-stream Flush the last; pictures paired with their units; P units
//     before a key, gaps, restarts (drain + close + recreate, never a mid-stream Reset), a larger stream (drain + reopen), a decode error
//     (wait for a key, ask for one), a unit over the AU slot, a fault (failed, nothing more called).
//  B. HwDecoder over a stubbed libSceVideodec2 (the stage-4 call sequence): AU slot i % 3 of 4 MiB,
//     the frame slot advancing on accepted only, no Flush between units, pictures read from the frame
//     slot they were written to, the strict reverse teardown returning every region, a real SIGSEGV in
//     Decode leaving the decoder dead with nothing more called or freed, Reset and reopen.
//  C. End to end: framed records (src/video_au.h) fed in arbitrary pieces through vfwd_reader into
//     the feeder and the stubbed decoder: every picture arrives once, in order, with its unit.
#include "discord/vdec_hw.hpp"

#include <cassert>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>

namespace vdec = hui::vdec;

static int cases;
#define CASE(name) (std::printf("ok %s\n", name), ++cases)

// ---- A. the feeder over a fake backend ----------------------------------------------------------
struct FakeBackend final : vdec::HwBackend
{
    bool open_ = false, dead_ = false;
    unsigned mw = 0, mh = 0;
    std::vector<std::uint64_t> held; // pts of units not yet output (depth 1)
    std::vector<std::string> ops;
    int fail_decode_at = -1, fault_decode_at = -1, decodes = 0, reset_rc = 0;
    std::uint8_t pixels[64 * 48 * 3 / 2] = {};
    std::uint64_t out_pts = 0;

    int open(unsigned w, unsigned h, std::string *) override
    {
        ops.push_back("open " + std::to_string(w) + "x" + std::to_string(h));
        open_ = true;
        mw = w, mh = h;
        held.clear();
        return 0;
    }
    bool is_open() const override { return open_; }
    unsigned max_w() const override { return mw; }
    unsigned max_h() const override { return mh; }
    void picture(std::uint64_t pts, vdec::HwPicture *pic)
    {
        out_pts = pts;
        std::memset(pixels, static_cast<int>(pts & 0xff), sizeof pixels);
        pic->y = pixels;
        pic->uv = pixels + 64 * 48;
        pic->width = 64, pic->height = 48, pic->pitch = 64;
    }
    int decode(const std::uint8_t *au, std::size_t n, std::uint64_t pts, vdec::HwPicture *pic) override
    {
        assert(!dead_ && open_);
        const int i = decodes++;
        ops.push_back("decode " + std::to_string(pts));
        if (i == fault_decode_at)
        {
            dead_ = true;
            return vdec::kHwDead;
        }
        if (!n || n > VFWD_MAX_AU)
            return vdec::kHwTooBig;
        if (i == fail_decode_at)
            return static_cast<int>(0x811d0205);
        assert(au[0] == 0 && au[1] == 0 && au[2] == 0 && au[3] == 1);
        held.push_back(pts);
        if (held.size() > 1)
        {
            picture(held.front(), pic);
            held.erase(held.begin());
            return 1;
        }
        return 0;
    }
    int flush(vdec::HwPicture *pic) override
    {
        assert(!dead_ && open_);
        ops.push_back("flush");
        if (held.empty())
            return 0;
        picture(held.front(), pic);
        held.erase(held.begin());
        return 1;
    }
    int reset() override
    {
        ops.push_back("reset");
        held.clear();
        return reset_rc;
    }
    void close() override
    {
        if (open_)
            ops.push_back("close");
        open_ = false;
        held.clear();
    }
    bool dead() const override { return dead_; }
    std::uint64_t direct_bytes() const override { return 0; }
    std::uint64_t flexible_bytes() const override { return 0; }
    bool did(const std::string &op) const
    {
        for (const std::string &o : ops)
            if (o == op)
                return true;
        return false;
    }
    int count(const char *prefix) const
    {
        int n = 0;
        for (const std::string &o : ops)
            n += o.rfind(prefix, 0) == 0;
        return n;
    }
};

std::uint64_t g_clock = 0;
std::uint64_t fake_clock() { return g_clock += 100; }

static vfwd_hdr rec(std::uint64_t seq, unsigned flags, std::uint32_t gen = 1, std::uint32_t len = 16, unsigned w = 0,
                    unsigned h = 0)
{
    vfwd_hdr r{};
    r.au_len = flags & VFWD_FLAG_EOS ? 0 : len;
    r.seq = seq;
    r.at_us = 1000 * seq;
    r.flags = flags;
    r.gen = gen;
    r.width = w;
    r.height = h;
    return r;
}

static const std::uint8_t kAu[32] = {0, 0, 0, 1, 0x65, 1, 2, 3};

static void test_feeder_steady()
{
    FakeBackend b;
    vdec::HwFeeder f(b, fake_clock);
    std::vector<std::uint64_t> got;
    std::vector<unsigned> from_meta_w;
    auto sink = [&](const vdec::HwPicture &pic, const vdec::HwFrameMeta &m) {
        assert(pic.y[0] == static_cast<std::uint8_t>(m.seq & 0xff)); // the picture is the unit's own
        got.push_back(m.seq);
        from_meta_w.push_back(m.width);
    };
    vfwd_hdr r = rec(1, VFWD_FLAG_KEY | VFWD_FLAG_RESTART, 1, 16, 1280, 720);
    f.feed(r, kAu, sink);
    assert(b.did("open 1280x720") && got.empty()); // the first Decode: valid=0, nothing out
    for (std::uint64_t s = 2; s <= 10; ++s)
    {
        r = rec(s, 0);
        f.feed(r, kAu, sink);
        assert(got.size() == s - 1 && got.back() == s - 1); // each Decode returns the previous unit
    }
    assert(b.count("flush") == 0); // no Flush between units
    r = rec(11, VFWD_FLAG_EOS);
    f.feed(r, nullptr, sink); // end of stream: the last picture through Flush
    assert(got.size() == 10 && got.back() == 10 && b.count("flush") == 2 && f.stats().from_flush == 1);
    assert(from_meta_w.front() == 1280 && f.stats().pictures == 10 && f.stats().decodes == 10);
    assert(f.stats().decode_us.size() == 10 && f.stats().decode_us[0] == 100);
    // after EOS a P unit waits for a key, and asks for one
    r = rec(12, 0);
    f.feed(r, kAu, sink);
    assert(f.stats().decodes == 10 && f.take_want_key() && !f.take_want_key());
    CASE("feeder: depth 1 (first Decode none, then the previous unit's), no Flush between, EOS Flush gives the last");
}

static void test_feeder_edges()
{
    FakeBackend b;
    vdec::HwFeeder f(b, fake_clock);
    std::vector<std::uint64_t> got;
    auto sink = [&](const vdec::HwPicture &, const vdec::HwFrameMeta &m) { got.push_back(m.seq); };
    vfwd_hdr r = rec(1, 0);
    f.feed(r, kAu, sink); // P before any key: nothing opened, nothing decoded
    assert(b.ops.empty() && f.follow().dropped == 1 && f.take_want_key());
    r = rec(2, VFWD_FLAG_KEY, 1, 16, 320, 180);
    f.feed(r, kAu, sink);
    r = rec(3, 0);
    f.feed(r, kAu, sink);
    assert(b.did("open 1280x720") && got == std::vector<std::uint64_t>{2});
    r = rec(5, 0); // 4 missing: a gap; dropped until a key
    f.feed(r, kAu, sink);
    assert(b.count("decode") == 2 && f.follow().gaps == 1 && f.take_want_key());
    r = rec(6, VFWD_FLAG_KEY);
    f.feed(r, kAu, sink); // decodes; the decoder still holds 3 -> out comes 3
    assert(got.back() == 3);
    // A restart (new generation) with a larger stream: drain (the held 6 comes out), close, recreate at
    // 1920x1088. No mid-stream Reset (it can wedge the decoder): a fresh CreateDecoder + Reset instead.
    r = rec(7, VFWD_FLAG_KEY | VFWD_FLAG_RESTART, 2, 16, 1920, 1080);
    f.feed(r, kAu, sink);
    assert(got.back() == 6 && !b.did("reset") && b.did("close") && b.did("open 1920x1088") && f.stats().reopens == 1);
    r = rec(8, 0, 2);
    f.feed(r, kAu, sink);
    assert(got.back() == 7);
    // A smaller stream after a restart: recreated at its own (smaller) config, memory given back.
    r = rec(9, VFWD_FLAG_KEY | VFWD_FLAG_RESTART, 3, 16, 640, 360);
    f.feed(r, kAu, sink);
    assert(b.count("open") == 3 && b.ops[b.ops.size() - 2] == "open 1280x720");
    // A unit too big for the AU slot: an error, the chain waits for a key, a key is asked for.
    r = rec(10, 0, 3, VFWD_MAX_AU + 1);
    static std::uint8_t big[VFWD_MAX_AU + 1];
    std::memcpy(big, kAu, sizeof kAu);
    f.feed(r, big, sink);
    assert(f.stats().too_big == 1 && f.take_want_key());
    r = rec(11, 0, 3);
    f.feed(r, kAu, sink);
    assert(f.follow().dropped >= 2);
    // A library error rc on a key: counted, wait again.
    b.fail_decode_at = b.decodes;
    r = rec(12, VFWD_FLAG_KEY, 3);
    f.feed(r, kAu, sink);
    assert(f.stats().decode_errors == 2 && f.stats().last_error == static_cast<int>(0x811d0205) && f.take_want_key());
    r = rec(13, VFWD_FLAG_KEY, 3);
    f.feed(r, kAu, sink);
    assert(!f.failed());
    // Duplicates are skipped without a decode.
    const int before = b.count("decode");
    r = rec(13, VFWD_FLAG_KEY, 3);
    f.feed(r, kAu, sink);
    assert(b.count("decode") == before && f.follow().duplicates == 1);
    // Another restart: recreated again, and Reset is still never called mid-stream.
    b.reset_rc = static_cast<int>(0x811d0101);
    r = rec(14, VFWD_FLAG_KEY | VFWD_FLAG_RESTART, 4, 16, 640, 360);
    f.feed(r, kAu, sink);
    assert(b.count("open") == 4 && b.count("reset") == 0 && !f.failed());
    // Portrait is not supported in hardware: failed (the caller falls back to software).
    FakeBackend b2;
    vdec::HwFeeder f2(b2, fake_clock);
    r = rec(1, VFWD_FLAG_KEY, 1, 16, 720, 1280);
    f2.feed(r, kAu, sink);
    assert(f2.failed() && b2.ops.empty());
    CASE("feeder: P before key, gap, restart drains + recreates (no mid-stream Reset), too big, rc error, duplicate, "
         "portrait refused");
}

static void test_feeder_fault()
{
    FakeBackend b;
    vdec::HwFeeder f(b, fake_clock);
    int pictures = 0;
    auto sink = [&](const vdec::HwPicture &, const vdec::HwFrameMeta &) { ++pictures; };
    b.fault_decode_at = 3;
    vfwd_hdr r = rec(1, VFWD_FLAG_KEY, 1, 16, 1280, 720);
    f.feed(r, kAu, sink);
    for (std::uint64_t s = 2; s <= 8; ++s)
    {
        r = rec(s, 0);
        f.feed(r, kAu, sink);
    }
    assert(f.failed() && std::strcmp(f.fail_reason(), "decode faulted") == 0);
    assert(b.count("decode") == 4 && pictures == 2); // nothing called after the fault
    f.drain(sink);
    assert(b.count("flush") == 0);
    CASE("feeder: a fault stops it (failed, no further call, no drain)");
}

// ---- B. HwDecoder over a stubbed library --------------------------------------------------------
struct Lib;
Lib *g_lib;
constexpr unsigned kW = 64, kCodedH = 48, kPitch = 128; // a 64-wide picture, coded 48 rows

struct Lib final : vdec::Stage3Platform
{
    struct Region
    {
        const char *name;
        std::uint64_t size = 0;
        int prot = 0;
        void *addr = nullptr;
        bool allocated = false;
    };
    Region regions[6] = {{"compute"}, {"cpu"}, {"gpu"}, {"cpu_gpu"}, {"frames"}, {"au"}};
    vdec::ModuleView module;
    std::vector<std::string> ops, lines;
    std::vector<std::uint8_t> held; // unit ids held by the decoder (depth 1)
    int fault_at = -1, decodes = 0, flushes_since_decode = 0;
    unsigned max_w = 0;
    bool loaded = false;

    Lib()
    {
        g_lib = this;
        std::uintptr_t lo = ~std::uintptr_t{0}, hi = 0;
        for (std::size_t i = 0; i < vdec::kSymbolCount3; ++i)
        {
            const std::uintptr_t f = core_dlsym(nullptr, vdec::kSymbols3[i]);
            lo = std::min(lo, f);
            hi = std::max(hi, f);
        }
        module.name = "libSceVideodec2.sprx";
        module.count = 1;
        module.seg[0] = {lo & ~std::uintptr_t{0xfff}, (hi - (lo & ~std::uintptr_t{0xfff})) + 0x1000, 0x5};
    }
    void free_all()
    {
        for (auto &r : regions)
        {
            std::free(r.addr);
            r.addr = nullptr;
            r.allocated = false;
        }
    }
    bool all_free() const
    {
        for (const auto &r : regions)
            if (r.addr || r.allocated)
                return false;
        return true;
    }
    int rec(const std::string &s)
    {
        ops.push_back(s);
        return 0;
    }
    int load_sysmodule(std::uint16_t id) override
    {
        assert(id == 0xcf);
        loaded = true;
        return rec("load");
    }
    int open_library(std::string *path) override
    {
        *path = "-";
        return -1;
    }
    int dlsym(int, const char *, void **a) override
    {
        *a = nullptr;
        return static_cast<int>(0x80020003); // as on the console: by name only through the core
    }
    void emit(const char *line) override { lines.emplace_back(line); }
    int pid() override { return static_cast<int>(getpid()); }
    unsigned long long thread_id() override { return 1; }
    std::string identity() override { return "test"; }
    unsigned run_marker() override { return 1; }
    int sysmodule_handle(std::uint16_t, int *h) override
    {
        *h = 0x20f7;
        return 0;
    }
    int module_list(std::vector<int> *h) override
    {
        *h = {0x20f7};
        return 0;
    }
    int module_info(int handle, vdec::ModuleView *out) override
    {
        assert(handle == 0x20f7);
        *out = module;
        return 0;
    }
    int virtual_query(std::uintptr_t, vdec::RegionView *) override { return -1; }
    std::uint64_t direct_memory_size() override { return 0x2dc000000ull; }
    int place(int i, std::uint64_t size, int prot, void **addr)
    {
        Region &r = regions[i];
        r.size = size;
        r.prot = prot;
        if (posix_memalign(&r.addr, 0x4000, size))
            std::abort();
        std::memset(r.addr, 0, size);
        *addr = r.addr;
        return rec(std::string("map:") + r.name);
    }
    int allocate_direct(std::uint64_t size, std::uint64_t align, int type, std::int64_t *phys) override
    {
        assert(align == 0x4000 && type == 12 && size % 0x4000 == 0);
        for (int i = 0; i < 6; ++i)
            if (i != 1 && !regions[i].allocated && !regions[i].addr)
            {
                regions[i].allocated = true;
                regions[i].size = size;
                *phys = (i + 1) * 0x4000;
                return rec(std::string("alloc:") + regions[i].name);
            }
        std::abort();
    }
    int map_direct(void **addr, std::uint64_t size, int prot, std::int64_t phys, std::uint64_t align) override
    {
        const int i = static_cast<int>(phys / 0x4000 - 1);
        assert(regions[i].allocated && regions[i].size == size && align == 0x4000);
        return place(i, size, prot, addr);
    }
    int release_direct(std::int64_t phys, std::uint64_t size) override
    {
        Region &r = regions[phys / 0x4000 - 1];
        assert(r.allocated && !r.addr && r.size == size);
        r.allocated = false;
        return rec(std::string("free:") + r.name);
    }
    int map_flexible(void **addr, std::uint64_t size, int prot, const char *name) override
    {
        assert(prot == 3 && std::strcmp(name, "VdecCpu") == 0);
        regions[1].allocated = true;
        return place(1, size, prot, addr);
    }
    int unmap(void *addr, std::uint64_t size) override
    {
        for (auto &r : regions)
            if (r.addr == addr)
            {
                assert(r.size == size);
                std::free(r.addr);
                r.addr = nullptr;
                if (&r == &regions[1])
                    r.allocated = false;
                return rec(std::string("unmap:") + r.name);
            }
        std::abort();
    }
    int unload_sysmodule(std::uint16_t) override
    {
        loaded = false;
        return rec("unload");
    }
    long call_timeout_ms() override { return 2000; }

    // the library
    static int query(vdec::ComputeMemoryInfo *m)
    {
        assert(m->size == 24);
        m->cpu_gpu_size = 4805376;
        return g_lib->rec("query");
    }
    static int queue(const vdec::ComputeConfigInfo *c, const vdec::ComputeMemoryInfo *m, void **q)
    {
        assert(c->size == 16 && m->cpu_gpu == g_lib->regions[0].addr && m->cpu_gpu_size == 4816896);
        *q = m->cpu_gpu;
        return g_lib->rec("queue");
    }
    static int decmem(const vdec::DecoderConfigInfo *c, vdec::DecoderMemoryInfo *m)
    {
        assert(c->size == 72 && c->profile == 100 && c->max_level == 51 && c->pipeline_depth == 1 &&
               c->max_dpb_frames == 4 && c->resource_type == 1 && c->codec_type == 1 && c->cpu_priority == 700);
        assert(c->compute_queue == reinterpret_cast<std::uintptr_t>(g_lib->regions[0].addr));
        g_lib->max_w = static_cast<unsigned>(c->max_width);
        if (c->max_width == 1280)
        {
            assert(c->max_height == 720);
            m->cpu_size = 15142400, m->gpu_size = 14657536, m->cpu_gpu_size = 6319872, m->max_frame_size = 1386496;
        }
        else
        {
            assert(c->max_width == 1920 && c->max_height == 1088);
            m->cpu_size = 20959104, m->gpu_size = 34820096, m->cpu_gpu_size = 12175104, m->max_frame_size = 3346432;
        }
        m->frame_alignment = 256;
        return g_lib->rec("decmem " + std::to_string(c->max_width));
    }
    static int create(const vdec::DecoderConfigInfo *, const vdec::DecoderMemoryInfo *m, void **d)
    {
        assert(m->cpu == g_lib->regions[1].addr && m->gpu == g_lib->regions[2].addr && m->cpu_gpu == g_lib->regions[3].addr);
        *d = g_lib;
        g_lib->held.clear();
        return g_lib->rec("create");
    }
    static int reset(void *d)
    {
        assert(d == g_lib);
        g_lib->held.clear();
        return g_lib->rec("reset");
    }
    static int del(void *d)
    {
        assert(d == g_lib);
        return g_lib->rec("delete");
    }
    static int rel(void *q)
    {
        assert(q == g_lib->regions[0].addr);
        return g_lib->rec("release_queue");
    }
    static void picture(std::uint8_t id, vdec::FrameBuffer *fb, vdec::OutputInfo *out)
    {
        auto *buf = static_cast<std::uint8_t *>(fb->buffer);
        auto *pool = static_cast<std::uint8_t *>(g_lib->regions[4].addr);
        assert(buf >= pool && (buf - pool) % static_cast<std::ptrdiff_t>(fb->buffer_size) == 0);
        assert(fb->buffer_size == g_lib->regions[4].size / 3);
        std::memset(buf, id, kPitch * kCodedH);                       // luma
        std::memset(buf + kPitch * kCodedH, id ^ 0x80, kPitch * kCodedH / 2); // chroma right after the coded rows
        fb->accepted = 1;
        out->valid = 1, out->picture_count = 1, out->codec = 1, out->buffer = buf, out->buffer_size = fb->buffer_size;
        out->width = kW, out->height = kCodedH, out->pitch = kPitch, out->pitch_bytes = kPitch;
    }
    static int decode(void *d, vdec::InputData *in, vdec::FrameBuffer *fb, vdec::OutputInfo *out)
    {
        Lib &s = *g_lib;
        assert(d == g_lib && in->size == 48 && fb->size == 32 && out->size == 56 && !out->valid);
        const int i = s.decodes++;
        auto *au_pool = static_cast<std::uint8_t *>(s.regions[5].addr);
        assert(s.regions[5].size == 3ull * VFWD_MAX_AU);
        assert(in->au >= au_pool && static_cast<std::uint8_t *>(in->au) < au_pool + s.regions[5].size);
        assert((static_cast<std::uint8_t *>(in->au) - au_pool) % VFWD_MAX_AU == 0); // a slot start
        assert(in->dts == UINT64_MAX && in->attached == 0);
        const auto *au = static_cast<const std::uint8_t *>(in->au);
        assert(au[0] == 0 && au[1] == 0 && au[2] == 0 && au[3] == 1 && in->au_size >= 6);
        s.ops.push_back("decode#" + std::to_string(i) + " slot=" +
                        std::to_string((au - au_pool) / VFWD_MAX_AU) + " pts=" + std::to_string(in->pts));
        s.flushes_since_decode = 0;
        if (i == s.fault_at)
        {
            volatile int *bad = reinterpret_cast<volatile int *>(0x40);
            return *bad; // a real SIGSEGV inside "Decode"
        }
        s.held.push_back(au[5]);
        if (s.held.size() > 1)
        {
            picture(s.held.front(), fb, out);
            s.held.erase(s.held.begin());
        }
        return 0;
    }
    static int flush(void *d, vdec::FrameBuffer *fb, vdec::OutputInfo *out)
    {
        assert(d == g_lib);
        Lib &s = *g_lib;
        s.ops.push_back("flush");
        if (s.held.empty())
            return 0;
        picture(s.held.front(), fb, out);
        s.held.erase(s.held.begin());
        return 0;
    }
    std::uintptr_t core_dlsym(const char *, const char *sym) override
    {
        const std::uintptr_t f[] = {
            reinterpret_cast<std::uintptr_t>(&query),  reinterpret_cast<std::uintptr_t>(&queue),
            reinterpret_cast<std::uintptr_t>(&decmem), reinterpret_cast<std::uintptr_t>(&create),
            reinterpret_cast<std::uintptr_t>(&decode), reinterpret_cast<std::uintptr_t>(&del),
            reinterpret_cast<std::uintptr_t>(&rel),    reinterpret_cast<std::uintptr_t>(&reset),
            reinterpret_cast<std::uintptr_t>(&flush)};
        for (std::size_t i = 0; i < vdec::kSymbolCount3; ++i)
            if (!std::strcmp(sym, vdec::kSymbols3[i]))
                return f[i];
        return 0;
    }
    int index_of(const std::string &op) const
    {
        for (std::size_t i = 0; i < ops.size(); ++i)
            if (ops[i] == op)
                return static_cast<int>(i);
        return -1;
    }
};

static std::vector<std::uint8_t> unit(std::uint8_t id, bool key)
{
    return {0, 0, 0, 1, static_cast<std::uint8_t>(key ? 0x65 : 0x41), id, 0xaa, 0xbb};
}

static void test_decoder_sequence()
{
    Lib lib;
    {
        vdec::HwDecoder d(lib);
        std::string why;
        assert(d.open(1280, 720, &why) == 0 && d.is_open());
        const std::vector<std::string> start = {"load", "query", "alloc:compute", "map:compute", "queue", "decmem 1280",
                                                "map:cpu", "alloc:gpu", "map:gpu", "alloc:cpu_gpu", "map:cpu_gpu",
                                                "alloc:frames", "map:frames", "alloc:au", "map:au", "create", "reset"};
        assert(std::vector<std::string>(lib.ops.begin(), lib.ops.begin() + start.size()) == start);
        // stage 4's 720p numbers, 16K-rounded; AU slots of 4 MiB
        assert(d.flexible_bytes() == 15155200 && lib.regions[1].prot == 3);
        // every direct region 0x33 (compute, gpu, cpu_gpu, frames, AU pool); flexible 0x03
        for (int k : {0, 2, 3, 4, 5})
            assert(lib.regions[k].prot == 0x33);
        // each bring-up stage logged before it is entered
        for (const char *step : {"step=begin", "step=sysmodule", "step=resolve", "step=query_compute", "step=alloc_queue",
                                 "step=query_decoder", "step=allocate", "step=create_decoder", "step=reset"})
        {
            bool seen = false;
            for (const std::string &l : lib.lines)
                seen |= l.find(step) != std::string::npos;
            assert(seen);
        }
        const std::uint64_t direct = 4816896 + 14663680 + 6324224 + 3 * 1392640 + 3 * 4194304;
        assert(d.direct_bytes() == direct);
        std::printf("   720p config: direct %llu B (%.1f MiB), flexible %llu B (%.1f MiB)\n",
                    static_cast<unsigned long long>(direct), direct / 1048576.0,
                    static_cast<unsigned long long>(d.flexible_bytes()), d.flexible_bytes() / 1048576.0);
        std::vector<int> out_ids;
        std::vector<const std::uint8_t *> bufs;
        for (int i = 0; i < 7; ++i)
        {
            const auto u = unit(static_cast<std::uint8_t>(10 + i), i == 0);
            vdec::HwPicture pic;
            const int rc = d.decode(u.data(), u.size(), static_cast<std::uint64_t>(i), &pic);
            assert(rc == (i == 0 ? 0 : 1));
            if (rc == 1)
            {
                assert(pic.width == kW && pic.height == kCodedH && pic.pitch == kPitch && !pic.error);
                assert(pic.uv == pic.y + kPitch * kCodedH && pic.uv[0] == (pic.y[0] ^ 0x80));
                out_ids.push_back(pic.y[0]);
                bufs.push_back(pic.y);
            }
        }
        assert((out_ids == std::vector<int>{10, 11, 12, 13, 14, 15}));
        // AU slot i % 3, and frame slots 0,1,2,0,... (the slot moves only when accepted: decode #0 was not)
        for (int i = 0; i < 7; ++i)
            assert(lib.index_of("decode#" + std::to_string(i) + " slot=" + std::to_string(i % 3) + " pts=" +
                                std::to_string(i)) >= 0);
        const auto *frames = static_cast<const std::uint8_t *>(lib.regions[4].addr);
        const std::uint64_t slot = lib.regions[4].size / 3;
        for (std::size_t k = 0; k < bufs.size(); ++k)
            assert(static_cast<std::uint64_t>(bufs[k] - frames) == (k % 3) * slot);
        for (const std::string &o : lib.ops)
            assert(o != "flush"); // no Flush between units
        vdec::HwPicture pic;
        assert(d.flush(&pic) == 1 && pic.y[0] == 16 && d.flush(&pic) == 0); // end of stream: the last, then empty
        // Reset mid-stream, then a key again: first Decode none, then pictures
        assert(d.reset() == 0);
        auto u = unit(40, true);
        assert(d.decode(u.data(), u.size(), 40, &pic) == 0);
        u = unit(41, false);
        assert(d.decode(u.data(), u.size(), 41, &pic) == 1 && pic.y[0] == 40);
        // too big and empty units never reach the library
        static std::uint8_t big[VFWD_MAX_AU + 1] = {0, 0, 0, 1, 0x41, 1};
        const int before = lib.decodes;
        assert(d.decode(big, sizeof big, 1, &pic) == vdec::kHwTooBig && d.decode(big, 0, 1, &pic) == vdec::kHwTooBig);
        assert(lib.decodes == before);
        // a larger config: close + open at 1920x1088
        lib.ops.clear();
        assert(d.open(1920, 1088, &why) == 0 && d.max_w() == 1920);
        const std::vector<std::string> teardown = {"delete", "unmap:au", "free:au", "unmap:frames", "free:frames",
                                                   "unmap:cpu_gpu", "free:cpu_gpu", "unmap:gpu", "free:gpu",
                                                   "unmap:cpu", "release_queue", "unmap:compute", "free:compute"};
        assert(std::vector<std::string>(lib.ops.begin(), lib.ops.begin() + teardown.size()) == teardown);
        assert(lib.index_of("decmem 1920") > 0 && lib.index_of("load") < 0); // the sysmodule stays loaded
        assert(d.direct_bytes() == 4816896 + 34832384 + 12189696 + 3 * 3358720ull + 3 * 4194304ull);
        std::printf("   1080p config: direct %llu B (%.1f MiB), flexible %llu B (%.1f MiB)\n",
                    static_cast<unsigned long long>(d.direct_bytes()), d.direct_bytes() / 1048576.0,
                    static_cast<unsigned long long>(d.flexible_bytes()), d.flexible_bytes() / 1048576.0);
        d.unload();
        assert(lib.all_free() && !lib.loaded && lib.ops.back() == "unload");
        bool clean = false;
        for (const std::string &l : lib.lines)
            clean = clean || l.find("hwdec close clean=1") != std::string::npos;
        assert(clean);
    }
    CASE("decoder: stage-4 sequence, depth 1, AU slot i%3 (4 MiB), frame slot on accepted, no Flush between, EOS "
         "Flush, mid-stream Reset, too big refused, reopen larger, strict reverse teardown, all freed");
}

static bool same_action(int sig, const struct sigaction &before)
{
    struct sigaction now{};
    sigaction(sig, nullptr, &now);
    return now.sa_handler == before.sa_handler && now.sa_flags == before.sa_flags;
}

static void test_decoder_fault()
{
    struct sigaction before{};
    sigaction(SIGSEGV, nullptr, &before);
    Lib lib;
    lib.fault_at = 2;
    {
        vdec::HwDecoder d(lib);
        std::string why;
        assert(d.open(1280, 720, &why) == 0);
        vdec::HwPicture pic;
        for (int i = 0; i < 5; ++i)
        {
            const auto u = unit(static_cast<std::uint8_t>(i), i == 0);
            const int rc = d.decode(u.data(), u.size(), static_cast<std::uint64_t>(i), &pic);
            if (i < 2)
                assert(rc >= 0);
            else
                assert(rc == vdec::kHwDead);
        }
        assert(d.dead() && !d.is_open() && lib.decodes == 3);
        assert(d.flush(&pic) == vdec::kHwDead && d.reset() == vdec::kHwDead);
        const std::size_t ops = lib.ops.size();
        d.close(); // nothing freed: the library's state is unknown
        assert(lib.ops.size() == ops && !lib.all_free());
        assert(d.open(1280, 720, &why) == vdec::kHwDead);
    } // the destructor calls nothing either
    assert(same_action(SIGSEGV, before)); // the guard put the handler back
    lib.free_all();                       // what the app's exit would return
    // the same fault through the feeder: failed, the caller falls back to software
    Lib lib2;
    lib2.fault_at = 1;
    {
        vdec::HwDecoder d(lib2);
        vdec::HwFeeder f(d);
        vfwd_hdr r = rec(1, VFWD_FLAG_KEY, 1, 8, 1280, 720);
        auto u = unit(1, true);
        f.feed(r, u.data(), nullptr);
        r = rec(2, 0, 1, 8);
        u = unit(2, false);
        f.feed(r, u.data(), nullptr);
        assert(f.failed() && std::strcmp(f.fail_reason(), "decode faulted") == 0);
    }
    lib2.free_all();
    CASE("decoder: a real SIGSEGV in Decode is recovered: dead, nothing more called or freed, handler restored");
}

// ---- C. framed records in pieces -> reader -> feeder -> decoder ----------------------------------
static void test_end_to_end()
{
    Lib lib;
    std::vector<std::uint8_t> batch;
    const int n = 40;
    for (int i = 0; i < n; ++i)
    {
        const bool key = i % 15 == 0;
        const auto u = unit(static_cast<std::uint8_t>(100 + i), key);
        vfwd_hdr h{};
        h.au_len = static_cast<std::uint32_t>(u.size());
        h.seq = static_cast<std::uint64_t>(i + 1);
        h.at_us = 5000 + static_cast<std::uint64_t>(i);
        h.flags = (key ? VFWD_FLAG_KEY : 0u) | (i == 0 ? VFWD_FLAG_RESTART : 0u);
        h.gen = 9;
        h.width = key ? 1280 : 0;
        h.height = key ? 720 : 0;
        std::uint8_t head[VFWD_HEADER];
        vfwd_put_header(head, &h);
        batch.insert(batch.end(), head, head + VFWD_HEADER);
        batch.insert(batch.end(), u.begin(), u.end());
    }
    for (std::size_t piece : {std::size_t{1}, std::size_t{7}, std::size_t{48}, std::size_t{4096}})
    {
        lib.ops.clear();
        lib.decodes = 0;
        vdec::HwDecoder d(lib);
        vdec::HwFeeder f(d);
        std::vector<std::uint64_t> seqs;
        auto sink = [&](const vdec::HwPicture &pic, const vdec::HwFrameMeta &m) {
            assert(pic.y[0] == static_cast<std::uint8_t>(100 + m.seq - 1) && m.at_us == 5000 + m.seq - 1);
            seqs.push_back(m.seq);
        };
        static std::uint8_t buf[VFWD_MAX_AU];
        vfwd_reader rd;
        vfwd_reader_init(&rd, buf, sizeof buf);
        for (std::size_t off = 0; off < batch.size();)
        {
            const std::size_t len = std::min(piece, batch.size() - off);
            std::size_t pos = 0;
            while (pos < len)
            {
                std::size_t used = 0;
                vfwd_hdr h{};
                const int rc = vfwd_reader_feed(&rd, batch.data() + off + pos, len - pos, &used, &h);
                assert(rc >= 0);
                pos += used;
                if (rc == 1)
                    f.feed(h, buf, sink);
            }
            off += len;
        }
        f.drain(sink);
        assert(seqs.size() == static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i)
            assert(seqs[static_cast<std::size_t>(i)] == static_cast<std::uint64_t>(i + 1));
        assert(f.stats().from_flush == 1 && f.stats().decodes == static_cast<unsigned>(n) && !f.failed());
        d.unload();
        assert(lib.all_free());
    }
    CASE("end to end: 40 framed units in pieces of 1/7/48/4096 B -> reader -> feeder -> decoder, every picture once, "
         "in order, paired with its unit");
}

int main()
{
    test_feeder_steady();
    test_feeder_edges();
    test_feeder_fault();
    test_decoder_sequence();
    test_decoder_fault();
    test_end_to_end();
    std::printf("vdec-hw-test: all %d cases passed\n", cases);
    return 0;
}
