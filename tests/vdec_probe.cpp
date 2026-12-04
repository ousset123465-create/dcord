// SPDX-License-Identifier: AGPL-3.0-or-later
// The videodec2 stage-1 probe (app/src/discord/vdec_probe.hpp) with a stubbed platform: module
// load fails, a symbol is missing, the query returns an error, the query returns a size. Each path
// logs and returns; the five functions stage 1 only resolves are never called. Plus the pref parser.
#include "discord/vdec_probe.hpp"
#include "discord/vdec_probe2.hpp"
#include "discord/vdec_probe3.hpp"
#include "discord/vdec_probe4.hpp"

#include <algorithm>
#include <cassert>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>

using namespace hui;

namespace
{

// Stand-in for the five functions stage 1 resolves but must never call.
extern "C" int forbidden_fn()
{
    std::fprintf(stderr, "FAIL: a function stage 1 must not call was called\n");
    std::abort();
}

struct Stub final : vdec::Platform
{
    int load_rc = 0;
    int handle = 7;
    std::vector<std::string> missing; // symbols neither dlsym nor the core finds
    bool dlsym_finds = true;          // false: only the core finds them (a native title on 13.00)
    vdec::QueryComputeFn query = nullptr;
    std::vector<std::string> lines;
    int dlsym_calls = 0, core_calls = 0;

    int load_sysmodule(std::uint16_t id) override
    {
        assert(id == 0x00CF);
        return load_rc;
    }
    int open_library(std::string *path) override
    {
        *path = "/sandbox/common/lib/libSceVideodec2.sprx";
        return handle;
    }
    void *address_of(const char *symbol) const
    {
        for (const std::string &m : missing)
            if (m == symbol)
                return nullptr;
        if (std::strcmp(symbol, vdec::kSymbols[0]) == 0)
            return reinterpret_cast<void *>(query);
        return reinterpret_cast<void *>(&forbidden_fn);
    }
    int dlsym(int h, const char *symbol, void **address) override
    {
        assert(h == handle);
        ++dlsym_calls;
        *address = dlsym_finds ? address_of(symbol) : nullptr;
        return *address ? 0 : static_cast<int>(0x80020002);
    }
    std::uintptr_t core_dlsym(const char *library, const char *symbol) override
    {
        assert(std::strcmp(library, "libSceVideodec2.sprx") == 0);
        ++core_calls;
        return reinterpret_cast<std::uintptr_t>(address_of(symbol));
    }
    void emit(const char *line) override
    {
        lines.emplace_back(line);
    }
    bool has(const char *needle) const
    {
        for (const std::string &l : lines)
            if (l.find(needle) != std::string::npos)
                return true;
        return false;
    }
    void print(const char *title) const
    {
        std::printf("--- %s\n", title);
        for (const std::string &l : lines)
            std::printf("  %s\n", l.c_str());
    }
};

Stub *g_current = nullptr;
int g_query_calls = 0;

// The "calling" line is out before the call: if the call kills the console, it is the last line.
void check_calling_line()
{
    ++g_query_calls;
    assert(g_current && !g_current->lines.empty());
    assert(g_current->lines.back() == "vdec-probe step=query sym=sceVideodec2QueryComputeMemoryInfo size=24 calling");
}
std::int32_t query_size(vdec::ComputeMemoryInfo *info)
{
    check_calling_line();
    assert(info->size == 24 && info->cpu_gpu_size == 0 && info->cpu_gpu == nullptr); // zeroed, size set
    info->cpu_gpu_size = 0x24000;
    return 0;
}
std::int32_t query_error(vdec::ComputeMemoryInfo *)
{
    check_calling_line();
    return static_cast<std::int32_t>(0x811d0200);
}

vdec::Outcome run(Stub &s)
{
    g_current = &s;
    g_query_calls = 0;
    const vdec::Outcome o = vdec::run(s, "test");
    assert(s.lines.front() == "vdec-probe start stage=1 build=test");
    assert(s.lines.back() == std::string("vdec-probe done result=") + vdec::outcome_name(o));
    for (const std::string &l : s.lines)
        assert(l.rfind("vdec-probe ", 0) == 0);
    return o;
}


// ---- Stage 2 (vdec_probe2.hpp) ------------------------------------------------------------------

struct Calls
{
    int query = 0, queue = 0, decmem = 0;
    std::vector<std::string> order;
};
Calls g_calls;
vdec::ComputeMemoryInfo g_seen_cm{};
vdec::DecoderConfigInfo g_seen_config{};
void *const kQueue = reinterpret_cast<void *>(0x7700001000ull);

std::int32_t s2_query_ok(vdec::ComputeMemoryInfo *info)
{
    ++g_calls.query;
    g_calls.order.push_back("query");
    assert(info->size == 24 && info->cpu_gpu_size == 0 && info->cpu_gpu == nullptr);
    info->cpu_gpu_size = 4805376; // the ovl29 console answer, 0x495300
    return 0;
}
std::int32_t s2_query_fault(vdec::ComputeMemoryInfo *)
{
    ++g_calls.query;
    volatile int *bad = reinterpret_cast<volatile int *>(static_cast<std::uintptr_t>(0x10));
    return *bad; // a real SIGSEGV
}
std::int32_t s2_query_slow(vdec::ComputeMemoryInfo *info)
{
    ++g_calls.query;
    usleep(600 * 1000); // past the 150 ms test timeout, then returns
    info->cpu_gpu_size = 4805376;
    return 0;
}
std::int32_t s2_queue_ok(const vdec::ComputeConfigInfo *cc, const vdec::ComputeMemoryInfo *cm, void **queue)
{
    ++g_calls.queue;
    g_calls.order.push_back("queue");
    assert(cc->size == 16 && cc->pipe_id == 0 && cc->queue_id == 0);
    g_seen_cm = *cm;
    *queue = kQueue;
    return 0;
}
std::int32_t s2_queue_error(const vdec::ComputeConfigInfo *, const vdec::ComputeMemoryInfo *, void **)
{
    ++g_calls.queue;
    g_calls.order.push_back("queue");
    return static_cast<std::int32_t>(0x811d0103);
}
std::int32_t s2_decmem_ok(const vdec::DecoderConfigInfo *config, vdec::DecoderMemoryInfo *mem)
{
    ++g_calls.decmem;
    g_calls.order.push_back("decmem");
    assert(mem->size == 72 && mem->cpu_size == 0);
    g_seen_config = *config;
    mem->cpu_size = 0x2a1234;
    mem->gpu_size = 0x1200000;
    mem->cpu_gpu_size = 0x81000;
    mem->max_frame_size = 3342336; // 2048 x 1088 x 1.5
    mem->frame_alignment = 256;
    return 0;
}

struct Stub2 : vdec::Stage3Platform
{
    // the app's own videodec2 module: one executable segment around the fake functions
    vdec::ModuleView module;
    int sys_rc = 0, sys_handle = 0x2a;
    int info_rc = 0;      // module_info for the own handle
    bool list_has = true; // the module list holds the own handle
    int open_rc = 0x2a;   // sceKernelLoadStartModule's answer
    bool dlsym_finds = false;
    std::uintptr_t core_offset = 0; // added to every core address (non-zero: outside the module)
    void *fns[6] = {};
    int alloc_rc = 0, map_rc = 0, release_calls = 0;
    std::uint64_t alloc_size = 0;
    int map_prot = 0;
    long timeout = 10000;
    int load_rc = 0;
    std::vector<std::string> lines;

    Stub2()
    {
        fns[0] = reinterpret_cast<void *>(&s2_query_ok);
        fns[1] = reinterpret_cast<void *>(&s2_queue_ok);
        fns[2] = reinterpret_cast<void *>(&s2_decmem_ok);
        for (int i = 3; i < 6; ++i)
            fns[i] = reinterpret_cast<void *>(&forbidden_fn);
    }
    void cover_functions()
    {
        std::uintptr_t lo = ~std::uintptr_t{0}, hi = 0;
        for (void *f : fns)
        {
            lo = std::min(lo, reinterpret_cast<std::uintptr_t>(f));
            hi = std::max(hi, reinterpret_cast<std::uintptr_t>(f));
        }
        module.name = "libSceVideodec2.sprx";
        module.count = 2;
        module.seg[0] = {lo & ~std::uintptr_t{0xfff}, (hi - (lo & ~std::uintptr_t{0xfff})) + 0x1000, 0x5};
        module.seg[1] = {0x9990000000ull, 0x4000, 0x3};
    }

    int load_sysmodule(std::uint16_t) override { return load_rc; }
    int open_library(std::string *path) override
    {
        *path = "/sandbox/common/lib/libSceVideodec2.sprx";
        return open_rc;
    }
    int dlsym(int handle, const char *symbol, void **address) override
    {
        assert(handle == sys_handle);
        *address = nullptr;
        for (std::size_t i = 0; i < vdec::kSymbolCount; ++i)
            if (dlsym_finds && std::strcmp(symbol, vdec::kSymbols[i]) == 0)
                *address = fns[i];
        return *address ? 0 : static_cast<int>(0x80020003);
    }
    std::uintptr_t core_dlsym(const char *, const char *symbol) override
    {
        for (std::size_t i = 0; i < vdec::kSymbolCount; ++i)
            if (std::strcmp(symbol, vdec::kSymbols[i]) == 0)
                return reinterpret_cast<std::uintptr_t>(fns[i]) + core_offset;
        return 0;
    }
    void emit(const char *line) override { lines.emplace_back(line); }
    int pid() override { return static_cast<int>(getpid()); }
    unsigned long long thread_id() override { return 0x1234; }
    std::string identity() override { return "app0_title=PPSA99072 sandbox=yes"; }
    unsigned run_marker() override { return 0xabc123; }
    int sysmodule_handle(std::uint16_t id, int *handle) override
    {
        assert(id == 0x00CF);
        *handle = sys_handle;
        return sys_rc;
    }
    int module_list(std::vector<int> *handles) override
    {
        *handles = {0x1, 0x2};
        if (list_has)
            handles->push_back(sys_handle);
        return 0;
    }
    int module_info(int handle, vdec::ModuleView *out) override
    {
        if (handle == sys_handle)
        {
            if (info_rc == 0)
                *out = module;
            return info_rc;
        }
        out->name = handle == 1 ? "libkernel.sprx" : "libc.sprx";
        out->count = 0;
        return 0;
    }
    int virtual_query(std::uintptr_t addr, vdec::RegionView *out) override
    {
        out->start = addr & ~std::uintptr_t{0x3fff};
        out->end = out->start + 0x4000;
        out->prot = 0x5;
        out->name = "libSceVideodec2.sprx";
        return 0;
    }
    std::uint64_t direct_memory_size() override { return 0x300000000ull; }
    int allocate_direct(std::uint64_t size, std::uint64_t align, int type, std::int64_t *phys) override
    {
        g_calls.order.push_back("alloc");
        assert(align == 0x4000 && type == 12);
        alloc_size = size;
        *phys = alloc_rc == 0 ? 0x10000000 : 0;
        return alloc_rc;
    }
    int map_direct(void **addr, std::uint64_t size, int prot, std::int64_t phys, std::uint64_t align) override
    {
        g_calls.order.push_back("map");
        assert(size == alloc_size && phys == 0x10000000 && align == 0x4000);
        map_prot = prot;
        *addr = map_rc == 0 ? reinterpret_cast<void *>(0x5500000000ull) : nullptr;
        return map_rc;
    }
    int release_direct(std::int64_t, std::uint64_t) override
    {
        ++release_calls;
        return 0;
    }
    long call_timeout_ms() override { return timeout; }
    int map_flexible(void **, std::uint64_t, int, const char *) override { std::abort(); }
    int unmap(void *, std::uint64_t) override { std::abort(); }
    int unload_sysmodule(std::uint16_t) override { std::abort(); }
    bool has(const char *needle) const
    {
        for (const std::string &l : lines)
            if (l.find(needle) != std::string::npos)
                return true;
        return false;
    }
    void print(const char *title) const
    {
        std::printf("--- %s\n", title);
        for (const std::string &l : lines)
            std::printf("  %s\n", l.c_str());
    }
};

vdec::Outcome2 run2(Stub2 &s)
{
    g_calls = Calls{};
    if (s.module.count == 0)
        s.cover_functions();
    const vdec::Outcome2 o = vdec::run_stage2(s, "test");
    assert(s.lines.front() == "vdec-probe start stage=2 build=test marker=00abc123");
    for (const std::string &l : s.lines)
        assert(l.rfind("vdec-probe ", 0) == 0);
    return o;
}

struct Stub3;
Stub3 *g_stage3;
struct Stub3 final : Stub2
{
    struct Region { const char *name; std::size_t size; int prot; void *addr = nullptr; bool allocated = false; };
    Region regions[6] = {{"compute", 4816896, 0x33}, {"cpu", 20971520, 3}, {"gpu", 34832384, 0x32},
                         {"cpu_gpu", 12189696, 0x33}, {"frames", 3 * 3358720, 0x32}, {"au", 3 * 8388608, 0x33}};
    std::string failure;
    std::vector<std::string> ops;
    bool needs_flush = false;
    bool flush_empty = false; // Flush returns rc 0 with valid == 0 too
    int record(const std::string &step) { ops.push_back(step); return failure == step ? -1 : 0; }
    Stub3()
    {
        g_stage3 = this;
        const std::uintptr_t addr = core_dlsym(nullptr, vdec::kSymbols3[0]);
        module.name = "libSceVideodec2.sprx";
        module.count = 1;
        // All fake exports are functions in this executable; include the whole test text range.
        module.seg[0] = {addr - 0x100000, 0x200000, 0x5};
    }
    ~Stub3() override
    {
        for (auto &r : regions) assert(!r.addr && !r.allocated);
    }
    int allocate_direct(std::uint64_t size, std::uint64_t align, int type, std::int64_t *phys) override
    {
        assert(align == 0x4000 && type == 12);
        for (int i = 0; i < 6; ++i)
            if (i != 1 && regions[i].size == size)
            {
                const int rc = record(std::string("alloc:") + regions[i].name);
                if (!rc) { regions[i].allocated = true; *phys = (i + 1) * 0x4000; }
                return rc;
            }
        std::abort();
    }
    int map(Region &r, void **addr)
    {
        const int rc = record(std::string("map:") + r.name);
        if (!rc) { if (posix_memalign(&r.addr, 0x4000, r.size)) std::abort(); *addr = r.addr; }
        return rc;
    }
    int map_direct(void **addr, std::uint64_t size, int prot, std::int64_t phys, std::uint64_t align) override
    {
        auto &r = regions[phys / 0x4000 - 1];
        assert(r.allocated && r.size == size && r.prot == prot && align == 0x4000);
        return map(r, addr);
    }
    int map_flexible(void **addr, std::uint64_t size, int prot, const char *) override
    {
        assert(size == regions[1].size && prot == 3);
        return map(regions[1], addr);
    }
    int unmap(void *addr, std::uint64_t size) override
    {
        for (auto &r : regions) if (r.addr == addr)
        {
            assert(size == r.size);
            std::free(r.addr); r.addr = nullptr;
            return record(std::string("unmap:") + r.name);
        }
        std::abort();
    }
    int release_direct(std::int64_t phys, std::uint64_t size) override
    {
        auto &r = regions[phys / 0x4000 - 1];
        assert(r.allocated && !r.addr && r.size == size);
        r.allocated = false;
        return record(std::string("free:") + r.name);
    }
    int unload_sysmodule(std::uint16_t id) override { assert(id == 0xcf); return record("unload"); }
    static int query(vdec::ComputeMemoryInfo *m) { m->cpu_gpu_size = 4816896; return 0; }
    static int queue(const vdec::ComputeConfigInfo *, const vdec::ComputeMemoryInfo *m, void **q)
    { *q = m->cpu_gpu; return g_stage3->record("queue"); }
    static int decmem(const vdec::DecoderConfigInfo *c, vdec::DecoderMemoryInfo *m)
    {
        assert(c->size == 72 && c->resource_type == 1 && c->codec_type == 1 && c->profile == 100 && c->max_level == 51);
        assert(c->max_width == 1920 && c->max_height == 1088 && c->max_dpb_frames == 4 && c->pipeline_depth == 1);
        assert(c->cpu_affinity == 0x3f && c->cpu_priority == 700 && c->optimize_progressive == 1);
        m->cpu_size = 20959104; m->gpu_size = 34820096; m->cpu_gpu_size = 12175104;
        m->max_frame_size = 3346432; m->frame_alignment = 256;
        return 0;
    }
    bool create_faults = false;
    static int create(const vdec::DecoderConfigInfo *, const vdec::DecoderMemoryInfo *m, void **dec)
    {
        if (g_stage3->create_faults)
        {
            g_stage3->record("create");
            volatile int *bad = reinterpret_cast<volatile int *>(0x20);
            return *bad; // a real SIGSEGV inside "the library"
        }
        for (int i = 0; i < 6; ++i) assert(g_stage3->regions[i].addr);
        assert(m->cpu == g_stage3->regions[1].addr && m->gpu == g_stage3->regions[2].addr &&
               m->cpu_gpu == g_stage3->regions[3].addr);
        *dec = g_stage3;
        return g_stage3->record("create");
    }
    static int reset(void *d) { assert(d == g_stage3); return g_stage3->record("reset"); }
    static int del(void *d) { assert(d == g_stage3); return g_stage3->record("delete"); }
    static int rel(void *q) { assert(q == g_stage3->regions[0].addr); return g_stage3->record("release_queue"); }
    static void picture(vdec::FrameBuffer *fb, vdec::OutputInfo *out)
    {
        assert(out->size == 56 && fb->buffer == g_stage3->regions[4].addr && fb->buffer_size == 3358720);
        std::memset(fb->buffer, 77, 3358720);
        out->valid = 1; out->picture_count = 1; out->buffer = fb->buffer; out->buffer_size = fb->buffer_size;
        out->width = 320; out->height = 180; out->pitch_bytes = 320;
    }
    static int decode(void *d, vdec::InputData *in, vdec::FrameBuffer *fb, vdec::OutputInfo *out)
    {
        assert(d == g_stage3 && in->size == 48 && in->au == g_stage3->regions[5].addr);
        assert(in->au_size == vdec::kAuSize && in->pts == 0 && in->dts == UINT64_MAX && in->attached == 0);
        assert(!std::memcmp(in->au, vdec::kAu, vdec::kAuSize));
        const int rc = g_stage3->record("decode");
        if (!rc && !g_stage3->needs_flush) picture(fb, out);
        return rc;
    }
    static int flush(void *d, vdec::FrameBuffer *fb, vdec::OutputInfo *out)
    {
        assert(d == g_stage3 && out->size == 56 && !out->valid);
        if (!g_stage3->flush_empty) picture(fb, out);
        return g_stage3->record("flush");
    }
    std::uintptr_t core_dlsym(const char *, const char *sym) override
    {
        const std::uintptr_t f[] = {reinterpret_cast<std::uintptr_t>(&query), reinterpret_cast<std::uintptr_t>(&queue),
            reinterpret_cast<std::uintptr_t>(&decmem), reinterpret_cast<std::uintptr_t>(&create),
            reinterpret_cast<std::uintptr_t>(&decode), reinterpret_cast<std::uintptr_t>(&del),
            reinterpret_cast<std::uintptr_t>(&rel), reinterpret_cast<std::uintptr_t>(&reset),
            reinterpret_cast<std::uintptr_t>(&flush)};
        for (std::size_t i = 0; i < vdec::kSymbolCount3; ++i)
            if (!std::strcmp(sym, vdec::kSymbols3[i])) return f[i];
        return 0;
    }
};

void test_stage3()
{
    using O = vdec::Outcome3;
    for (const char *failure : {"alloc:compute", "map:compute", "map:cpu", "alloc:gpu", "map:gpu",
                               "alloc:cpu_gpu", "map:cpu_gpu", "alloc:frames", "map:frames", "alloc:au", "map:au",
                               "create", "reset", "decode", "flush", "", "direct", "empty"})
    {
        Stub3 s;
        s.failure = failure;
        s.needs_flush = s.failure != "direct";
        s.flush_empty = s.failure == "empty";
        const O expected = !*failure || s.failure == "direct" ? O::frame_decoded : s.failure == "empty" ? O::no_picture :
                           s.failure == "create" ? O::create_failed :
                           s.failure == "reset" ? O::reset_failed : s.failure == "decode" || s.failure == "flush" ?
                           O::decode_failed : O::alloc_failed;
        assert(vdec::run_stage3(s, "host-stage3") == expected);
        assert(s.ops.back() == "unload");
        const auto count = [&](const char *op) { return std::count(s.ops.begin(), s.ops.end(), op); };
        const bool attempted_decode = expected == O::frame_decoded || expected == O::decode_failed;
        const bool attempted = attempted_decode || expected == O::no_picture;
        assert(count("decode") == attempted);
        assert(count("flush") == (s.needs_flush && (expected == O::frame_decoded || expected == O::no_picture ||
                                                    s.failure == "flush")));
        // CreateDecoder failing: no Reset, no Decode, no Flush, no DeleteDecoder (there is no decoder).
        if (expected == O::create_failed)
            assert(!count("reset") && !count("decode") && !count("flush") && !count("delete"));
        if (expected == O::reset_failed)
            assert(!count("decode") && !count("flush"));
        // Teardown: the strict reverse of the setup. DeleteDecoder, the decoder's regions newest first,
        // ReleaseComputeQueue, the compute region, the sysmodule.
        std::vector<std::string> cleanup;
        if (count("create") && s.failure != "create") cleanup.push_back("delete");
        auto region = [&](int i) {
            const std::string name = s.regions[i].name;
            if (count(("map:" + name).c_str()) && s.failure != "map:" + name) cleanup.push_back("unmap:" + name);
            if (count(("alloc:" + name).c_str()) && s.failure != "alloc:" + name) cleanup.push_back("free:" + name);
        };
        for (int i = 5; i >= 1; --i) region(i);
        if (count("queue")) cleanup.push_back("release_queue");
        region(0);
        cleanup.push_back("unload");
        assert(std::equal(cleanup.rbegin(), cleanup.rend(), s.ops.rbegin()));
        for (auto &r : s.regions) assert(!r.addr && !r.allocated); // everything returned
        if (expected == O::frame_decoded) assert(s.has("first4k") && s.has("buffer_in_slot0=1"));
        if (expected == O::no_picture) assert(s.has("step=flush rc=0x00000000 valid=0") && !s.has("first4k"));
        assert(s.has("prot_source=header_crib") == (count("map:au") > 0));
        assert(s.has((std::string("done result=") + vdec::outcome_name(expected)).c_str()));
        if (!*failure)
            s.print("stage 3: decode buffers, Flush returns the picture, strict reverse teardown");
    }
    // CreateDecoder really faults: recovered, logged with the step name, nothing after it is called and
    // nothing is freed (the library's state is unknown; the app's exit returns the memory).
    {
        struct sigaction before{};
        sigaction(SIGSEGV, nullptr, &before);
        Stub3 s;
        s.create_faults = true;
        assert(vdec::run_stage3(s, "host-stage3") == O::call_faulted);
        assert(s.ops.back() == "create");
        assert(s.has("step=create_decoder fault sig=11 addr=0x20") && s.has("recovered=1"));
        assert(s.has("stopped after=create_decoder how=faulted") && !s.has("teardown start"));
        assert(s.has("done result=call_faulted reason=create_decoder"));
        struct sigaction now{};
        sigaction(SIGSEGV, nullptr, &now);
        assert(now.sa_handler == before.sa_handler);
        // what the app's exit would return: the stub's bookkeeping, freed here so its destructor passes
        for (auto &r : s.regions) { std::free(r.addr); r.addr = nullptr; r.allocated = false; }
    }
    std::puts("vdec stage 3: CreateDecoder fault -> recovered, stopped, no teardown");
    std::puts("vdec stage 3: 18 cases passed (each allocation/map failing, create/reset/decode/flush failures, flush-needed, "
              "no picture after flush, picture without flush; strict reverse teardown in every case)");
}

// ---- Stage 4 (vdec_probe4.hpp) ------------------------------------------------------------------
// A model decoder: Decode i queues frame i; while more than `lag` are queued, the oldest is written into
// the FrameBuffer it was given (accepted=1, valid=1). Flush hands back one queued frame per call.
// lag 0: a picture from every Decode. lag 1: the pipeline depth 1 the console showed in stage 3.
// lag 99: pictures only through Flush. The pictures are synthetic, the references computed from them.

constexpr int kTW = 32, kTH = 18, kTPitch = 64, kTCodedH = 32; // a 32x18 picture, coded 32 rows, pitch 64
void test_picture(int frame, int salt, std::uint8_t *buf)
{
    for (int r = 0; r < kTCodedH; ++r)
        for (int c = 0; c < kTPitch; ++c)
            buf[r * kTPitch + c] = static_cast<std::uint8_t>(frame * 13 + salt + r * 3 + c);
    for (int r = 0; r < kTCodedH / 2; ++r)
        for (int c = 0; c < kTPitch; ++c)
            buf[(kTCodedH + r) * kTPitch + c] = static_cast<std::uint8_t>(frame * 29 + salt + r + c * 5 + 128);
}
struct TestSeq
{
    std::vector<std::uint8_t> bytes;
    std::vector<vdec::AuSpan> aus;
    std::vector<std::uint64_t> luma, chroma;
    vdec::SeqStream s{};
    TestSeq(const char *name, int frames, int salt)
    {
        std::vector<std::uint8_t> pic(kTPitch * kTCodedH * 3 / 2);
        for (int f = 0; f < frames; ++f)
        {
            aus.push_back({static_cast<std::uint32_t>(bytes.size()), 8});
            const std::uint8_t au[8] = {0, 0, 0, 1, static_cast<std::uint8_t>(f ? 0x41 : 0x65),
                                        static_cast<std::uint8_t>(f), static_cast<std::uint8_t>(salt), 0xaa};
            bytes.insert(bytes.end(), au, au + 8);
            test_picture(f, salt, pic.data());
            luma.push_back(vdec::fnv1a_rows(pic.data(), kTPitch, kTW, kTH));
            chroma.push_back(vdec::fnv1a_rows(pic.data() + kTPitch * kTCodedH, kTPitch, kTW, kTH / 2));
        }
        s = {name, kTW, kTH, frames, bytes.data(), bytes.size(), aus.data(), luma.data(), chroma.data()};
    }
};

std::uint64_t g_now = 0;
std::uint64_t fake_clock() { return g_now; }

struct Stub4;
Stub4 *g_stage4;
struct Stub4 final : Stub2
{
    struct Region { const char *name; std::size_t size; int prot; void *addr = nullptr; bool allocated = false; };
    Region regions[6] = {{"compute", 4816896, 0x33}, {"cpu", 0, 3}, {"gpu", 0, 0x32},
                         {"cpu_gpu", 0, 0x33}, {"frames", 0, 0x32}, {"au", 3 * 8388608, 0x33}};
    const vdec::SeqStream *seqs[2] = {};
    int pass = -1; // 0 or 1, from the decoder query
    int lag = 1;
    int corrupt = -1, drop = -1, fail_at = -1, fault_at = -1;
    std::vector<int> queued;
    int decodes = 0, flushes = 0;
    std::vector<std::string> ops;
    std::vector<int> max_widths;
    int record(const std::string &step) { ops.push_back(step); return 0; }
    Stub4(const vdec::SeqStream *a, const vdec::SeqStream *b)
    {
        g_stage4 = this;
        seqs[0] = a;
        seqs[1] = b;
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
    ~Stub4() override
    {
        for (auto &r : regions) assert(!r.addr && !r.allocated);
    }
    void free_all() // what the app's exit would return after a fault
    {
        for (auto &r : regions) { std::free(r.addr); r.addr = nullptr; r.allocated = false; }
    }
    int allocate_direct(std::uint64_t size, std::uint64_t align, int type, std::int64_t *phys) override
    {
        assert(align == 0x4000 && type == 12);
        for (int i = 0; i < 6; ++i)
            if (i != 1 && regions[i].size == size && !regions[i].allocated)
            {
                regions[i].allocated = true;
                *phys = (i + 1) * 0x4000;
                return record(std::string("alloc:") + regions[i].name);
            }
        std::abort();
    }
    int map(Region &r, void **addr)
    {
        if (posix_memalign(&r.addr, 0x4000, r.size)) std::abort();
        *addr = r.addr;
        return record(std::string("map:") + r.name);
    }
    int map_direct(void **addr, std::uint64_t size, int prot, std::int64_t phys, std::uint64_t align) override
    {
        auto &r = regions[phys / 0x4000 - 1];
        assert(r.allocated && r.size == size && r.prot == prot && align == 0x4000);
        return map(r, addr);
    }
    int map_flexible(void **addr, std::uint64_t size, int prot, const char *) override
    {
        assert(size == regions[1].size && prot == 3);
        return map(regions[1], addr);
    }
    int unmap(void *addr, std::uint64_t size) override
    {
        for (auto &r : regions) if (r.addr == addr)
        {
            assert(size == r.size);
            std::free(r.addr); r.addr = nullptr;
            return record(std::string("unmap:") + r.name);
        }
        std::abort();
    }
    int release_direct(std::int64_t phys, std::uint64_t size) override
    {
        auto &r = regions[phys / 0x4000 - 1];
        assert(r.allocated && !r.addr && r.size == size);
        r.allocated = false;
        return record(std::string("free:") + r.name);
    }
    int unload_sysmodule(std::uint16_t id) override { assert(id == 0xcf); return record("unload"); }
    static int query(vdec::ComputeMemoryInfo *m) { m->cpu_gpu_size = 4816896; return g_stage4->record("query"); }
    static int queue(const vdec::ComputeConfigInfo *, const vdec::ComputeMemoryInfo *m, void **q)
    { *q = m->cpu_gpu; return g_stage4->record("queue"); }
    static int decmem(const vdec::DecoderConfigInfo *c, vdec::DecoderMemoryInfo *m)
    {
        auto &s = *g_stage4;
        assert(c->size == 72 && c->profile == 100 && c->max_level == 51 && c->pipeline_depth == 1 && c->max_dpb_frames == 4);
        s.max_widths.push_back(c->max_width);
        s.pass = c->max_width == 1920 ? 0 : 1;
        assert(s.pass == 0 ? c->max_height == 1088 : (c->max_width == 1280 && c->max_height == 720));
        if (s.pass == 0)
        { m->cpu_size = 20959104; m->gpu_size = 34820096; m->cpu_gpu_size = 12175104; m->max_frame_size = 3346432; }
        else // not a scaled copy of the 1920x1088 answer: its own numbers
        { m->cpu_size = 11010048; m->gpu_size = 15007744; m->cpu_gpu_size = 5013504; m->max_frame_size = 1474560; }
        m->frame_alignment = 256;
        s.regions[1].size = vdec::align16k(m->cpu_size);
        s.regions[2].size = vdec::align16k(m->gpu_size);
        s.regions[3].size = vdec::align16k(m->cpu_gpu_size);
        s.regions[4].size = 3 * vdec::align16k(m->max_frame_size);
        s.queued.clear();
        s.decodes = 0;
        s.flushes = 0;
        return s.record("decmem");
    }
    static int create(const vdec::DecoderConfigInfo *, const vdec::DecoderMemoryInfo *, void **dec)
    { *dec = g_stage4; return g_stage4->record("create"); }
    static int reset(void *d) { assert(d == g_stage4); return g_stage4->record("reset"); }
    static int del(void *d) { assert(d == g_stage4); return g_stage4->record("delete"); }
    static int rel(void *q) { assert(q == g_stage4->regions[0].addr); return g_stage4->record("release_queue"); }
    // Writes frame f's picture into fb and fills the OutputInfo.
    static void emit_picture(int f, vdec::FrameBuffer *fb, vdec::OutputInfo *out)
    {
        auto &s = *g_stage4;
        auto *const pool = static_cast<std::uint8_t *>(s.regions[4].addr);
        auto *const buf = static_cast<std::uint8_t *>(fb->buffer);
        assert(buf >= pool && buf + fb->buffer_size <= pool + s.regions[4].size && fb->buffer_size == s.regions[4].size / 3);
        assert((buf - pool) % static_cast<std::ptrdiff_t>(fb->buffer_size) == 0);
        test_picture(f, s.seqs[s.pass] == s.seqs[0] ? 0 : 7, buf);
        if (f == s.corrupt) buf[kTPitch * 3 + 4] ^= 1; // one luma byte off
        fb->accepted = 1;
        out->valid = 1; out->picture_count = 1; out->codec = 1; out->buffer = buf; out->buffer_size = fb->buffer_size;
        out->width = kTW; out->height = kTCodedH; out->pitch = kTPitch; out->pitch_bytes = kTPitch;
    }
    static int decode(void *d, vdec::InputData *in, vdec::FrameBuffer *fb, vdec::OutputInfo *out)
    {
        auto &s = *g_stage4;
        const vdec::SeqStream &seq = *s.seqs[s.pass];
        const int i = s.decodes++;
        assert(d == g_stage4 && in->size == 48 && fb->size == 32 && out->size == 56 && !out->valid);
        assert(s.flushes == 0); // no Flush between frames
        auto *const au_pool = static_cast<std::uint8_t *>(s.regions[5].addr);
        assert(in->au == au_pool + (i % 3) * 8388608ull); // AU slot i % 3
        assert(in->au_size == seq.aus[i].size && !std::memcmp(in->au, seq.bytes + seq.aus[i].offset, in->au_size));
        assert(in->pts == static_cast<std::uint64_t>(i) && in->dts == UINT64_MAX && in->attached == 0);
        g_now += 100 + 10 * static_cast<std::uint64_t>(i);
        s.record("decode#" + std::to_string(i));
        if (i == s.fault_at)
        {
            volatile int *bad = reinterpret_cast<volatile int *>(0x30);
            return *bad; // a real SIGSEGV inside "Decode"
        }
        if (i == s.fail_at)
            return static_cast<int>(0x811d0205);
        if (i != s.drop)
            s.queued.push_back(static_cast<const std::uint8_t *>(in->au)[5]);
        if (static_cast<int>(s.queued.size()) > s.lag)
        {
            emit_picture(s.queued.front(), fb, out);
            s.queued.erase(s.queued.begin());
        }
        return 0;
    }
    static int flush(void *d, vdec::FrameBuffer *fb, vdec::OutputInfo *out)
    {
        auto &s = *g_stage4;
        assert(d == g_stage4 && out->size == 56 && !out->valid);
        ++s.flushes;
        g_now += 50;
        s.record("flush");
        if (!s.queued.empty())
        {
            emit_picture(s.queued.front(), fb, out);
            s.queued.erase(s.queued.begin());
        }
        return 0;
    }
    std::uintptr_t core_dlsym(const char *, const char *sym) override
    {
        const std::uintptr_t f[] = {reinterpret_cast<std::uintptr_t>(&query), reinterpret_cast<std::uintptr_t>(&queue),
            reinterpret_cast<std::uintptr_t>(&decmem), reinterpret_cast<std::uintptr_t>(&create),
            reinterpret_cast<std::uintptr_t>(&decode), reinterpret_cast<std::uintptr_t>(&del),
            reinterpret_cast<std::uintptr_t>(&rel), reinterpret_cast<std::uintptr_t>(&reset),
            reinterpret_cast<std::uintptr_t>(&flush)};
        for (std::size_t i = 0; i < vdec::kSymbolCount3; ++i)
            if (!std::strcmp(sym, vdec::kSymbols3[i])) return f[i];
        return 0;
    }
};

// Runs stage 4 with two test streams (12 and 6 frames). Counters are reset per pass by watching "decmem".
struct Stage4Run
{
    TestSeq a{"T12", 12, 0}, b{"T6", 6, 7};
    vdec::PassPlan plans[2] = {{&a.s, 1920, 1088}, {&b.s, 1280, 720}};
};
vdec::Stage4Result run4(Stub4 &s, Stage4Run &r)
{
    g_now = 1000;
    return vdec::run_stage4(s, "host-stage4", r.plans, 2, fake_clock);
}
std::size_t count_ops(const Stub4 &s, const std::string &op)
{
    return static_cast<std::size_t>(std::count(s.ops.begin(), s.ops.end(), op));
}
// Every pass: decode#0..decode#n-1 in order with no flush among them, then only flushes, then the teardown
// in strict reverse. `decoded` is how many Decodes the pass made.
void check_pass_order(const Stub4 &s, int pass, int decoded, std::size_t flushes_expected)
{
    int seen = -1;
    std::size_t at = 0;
    for (std::size_t i = 0; i < s.ops.size(); ++i)
        if (s.ops[i] == "decmem" && ++seen == pass) { at = i; break; }
    assert(seen == pass);
    for (int k = 0; k < decoded; ++k)
    {
        while (s.ops[at].rfind("decode#", 0) != 0) { assert(s.ops[at] != "flush"); ++at; }
        assert(s.ops[at] == "decode#" + std::to_string(k));
        ++at;
    }
    std::size_t f = 0;
    while (at < s.ops.size() && s.ops[at] == "flush") { ++f; ++at; }
    assert(f == flushes_expected);
    const std::vector<std::string> tail = {"delete", "unmap:au", "free:au", "unmap:frames", "free:frames", "unmap:cpu_gpu",
        "free:cpu_gpu", "unmap:gpu", "free:gpu", "unmap:cpu", "release_queue", "unmap:compute", "free:compute", "unload"};
    for (const std::string &t : tail) { assert(at < s.ops.size() && s.ops[at] == t); ++at; }
}
std::string line_with(const Stub4 &s, const char *needle)
{
    for (const std::string &l : s.lines)
        if (l.find(needle) != std::string::npos)
            return l;
    return "";
}

void test_stage4()
{
    using O = vdec::Outcome4;
    int cases = 0;
    // The real streams' tables: contiguous AUs covering every byte, IDR first, references distinct, and
    // frame 0 of the 320x180 stream is the picture stage 3 already matched on the console.
    for (const vdec::SeqStream *q : {&vdec::kSeq320, &vdec::kSeq720})
    {
        std::size_t at = 0;
        for (int i = 0; i < q->frames; ++i)
        {
            assert(q->aus[i].offset == at && q->aus[i].size > 0);
            const std::uint8_t *au = q->bytes + at;
            assert(au[0] == 0 && au[1] == 0 && au[2] == 0 && au[3] == 1);
            assert((au[4] & 0x1f) == (i == 0 ? 7 : 1)); // SPS first in the IDR AU, a P slice after
            at += q->aus[i].size;
            for (int k = 0; k < i; ++k) assert(q->luma[k] != q->luma[i]);
        }
        assert(at == q->size);
    }
    assert(vdec::kSeq320.frames == 12 && vdec::kSeq720.frames == 6 && vdec::kSeq320.width == 320 && vdec::kSeq720.height == 720);
    assert(vdec::kSeq320.luma[0] == vdec::kRefLumaFnv && vdec::kSeq320.chroma[0] == vdec::kRefChromaFnv);
    assert(vdec::kStage4Plans[0].max_width == 1920 && vdec::kStage4Plans[1].max_width == 1280 &&
           vdec::kStage4Plans[1].max_height == 720);
    ++cases;
    // A. Pipeline depth 1 (what stage 3 saw): Decode i returns frame i-1, the end Flush the last one.
    {
        Stage4Run r;
        Stub4 s(&r.a.s, &r.b.s);
        s.lag = 1;
        const vdec::Stage4Result res = run4(s, r);
        s.print("stage 4: lag 1, 12 + 6 frames, no flush between, flush at the end");
        assert(res.pass[0] == O::sequence_ok && res.pass[1] == O::sequence_ok && res.passes_run == 2);
        check_pass_order(s, 0, 12, 2); // 2 flushes: one picture, then drained
        check_pass_order(s, 1, 6, 2);
        assert(s.max_widths == (std::vector<int>{1920, 1280}));
        assert(s.has("seq summary pass=1 stream=T12 32x18 inputs=12 pictures=12 from_decode=11 from_flush=1 "
                     "flush_end=drained matched=12 mismatched=0 unchecked=0 errors=0 steady_state_without_flush=yes"));
        assert(s.has("seq summary pass=2 stream=T6 32x18 inputs=6 pictures=6 from_decode=5 from_flush=1"));
        assert(s.has("seq decode pass=1 frame=0 rc=0x00000000 valid=0 error=0 accepted=0 picture_count=0 au_slot=0 "
                     "fb_slot=0 au_size=8 pts=0 us=100 delivered_before=0"));
        assert(s.has("seq decode pass=1 frame=1 rc=0x00000000 valid=1 error=0 accepted=1 picture_count=1 au_slot=1 "
                     "fb_slot=0 au_size=8 pts=1 us=110 delivered_before=0"));
        assert(s.has("seq decode pass=1 frame=2 rc=0x00000000 valid=1 error=0 accepted=1 picture_count=1 au_slot=2 fb_slot=1"));
        assert(s.has("seq decode pass=1 frame=4 rc=0x00000000 valid=1 error=0 accepted=1 picture_count=1 au_slot=1 fb_slot=0"));
        assert(s.has("seq pic pass=1 n=0 via=decode call=1 error=0 slot=0 32x32 pitch=64"));
        assert(s.has("seq pic pass=1 n=11 via=flush call=0"));
        assert(s.has("seq flush pass=1 call=1 rc=0x00000000 valid=0"));
        // 12 Decodes of 100 + 10i us: min 100, lower median 150, max 210, sum 1860; first picture after
        // Decode 0 and 1 (100 + 110 us); wall adds the two flushes (50 each).
        assert(s.has("seq timing pass=1 decode_calls=12 decode_us min=100 median=150 max=210 sum=1860 flush_calls=2 "
                     "flush_us_sum=100 first_input_to_first_picture_us=210 first_picture_from=decode#1 wall_us=1960"));
        assert(s.has("seq timing pass=2 decode_calls=6 decode_us min=100 median=120 max=150 sum=750"));
        for (int f = 0; f < 12; ++f)
        {
            const std::string l = line_with(s, ("seq pic pass=1 n=" + std::to_string(f) + " ").c_str());
            assert(l.find("match=1 chroma=") != std::string::npos && l.find("ref=") != std::string::npos);
            assert(l.find(" match=0") == std::string::npos && l.find("same_as_frame=" + std::to_string(f) + " ") != std::string::npos);
            assert(l.find("chroma_rows=32") != std::string::npos);
        }
        assert(s.has("query_decoder pass=2 max=1280x720 rc=0x00000000 size_after=72 cpu_size=11010048 gpu_size=15007744"));
        assert(s.has("done pass=1 stream=T12 result=sequence_ok") && s.has("done pass=2 stream=T6 result=sequence_ok"));
        assert(s.has("stage4 end pass1=sequence_ok pass2=sequence_ok"));
        assert(count_ops(s, "unload") == 2 && !s.has("same_pid=0"));
        ++cases;
    }
    // B. Pictures only through Flush: still every frame correct, but the verdict says so plainly.
    {
        Stage4Run r;
        Stub4 s(&r.a.s, &r.b.s);
        s.lag = 99;
        const vdec::Stage4Result res = run4(s, r);
        assert(res.pass[0] == O::sequence_ok && res.pass[1] == O::sequence_ok);
        check_pass_order(s, 0, 12, 13);
        assert(s.has("from_decode=0 from_flush=12 flush_end=drained matched=12 mismatched=0 unchecked=0 errors=0 "
                     "steady_state_without_flush=no"));
        assert(s.has("first_picture_from=flush#0"));
        assert(s.has("seq flush_phase pass=1 decodes=12 pictures_so_far=0 outstanding=12 max_calls=13"));
        std::puts("--- stage 4: pictures only from Flush -> sequence_ok, steady_state_without_flush=no, 13 flushes");
        ++cases;
    }
    // C. A picture from every Decode: one Flush, which returns nothing.
    {
        Stage4Run r;
        Stub4 s(&r.a.s, &r.b.s);
        s.lag = 0;
        assert(run4(s, r).pass[0] == O::sequence_ok);
        check_pass_order(s, 0, 12, 1);
        assert(s.has("from_decode=12 from_flush=0 flush_end=drained") && s.has("first_picture_from=decode#0"));
        assert(s.has("first_input_to_first_picture_us=100 "));
        std::puts("--- stage 4: a picture from every Decode -> one empty Flush, steady_state_without_flush=yes");
        ++cases;
    }
    // D. One frame's pixels wrong: that frame match=0, the others match=1, result sequence_mismatch;
    //    the teardown is clean, so pass 2 still runs.
    {
        Stage4Run r;
        Stub4 s(&r.a.s, &r.b.s);
        s.corrupt = 5;
        const vdec::Stage4Result res = run4(s, r);
        assert(res.pass[0] == O::sequence_mismatch && res.pass[1] == O::sequence_mismatch); // frame 5 exists in both
        const std::string bad = line_with(s, "seq pic pass=1 n=5 ");
        assert(bad.find("match=0 chroma=") != std::string::npos && bad.find("same_as_frame=-1") != std::string::npos);
        assert(line_with(s, "seq pic pass=1 n=4 ").find("match=1 chroma=") != std::string::npos);
        assert(s.has("pictures=12 from_decode=11 from_flush=1 flush_end=drained matched=11 mismatched=1"));
        std::puts("--- stage 4: frame 5 corrupted -> n=5 match=0, 11 matched, sequence_mismatch, pass 2 still runs");
        ++cases;
    }
    // E. A frame never comes back: sequence_incomplete, after inputs - pictures + 1 Flushes at most.
    {
        Stage4Run r;
        Stub4 s(&r.a.s, &r.b.s);
        s.drop = 7;
        assert(run4(s, r).pass[0] == O::sequence_incomplete);
        assert(s.has("pictures=11 from_decode=10 from_flush=1") && s.has("result=sequence_incomplete"));
        // frames 7.. arrive one place early: the check names it (n=7 is frame 8)
        assert(line_with(s, "seq pic pass=1 n=7 ").find("same_as_frame=8 ") != std::string::npos);
        std::puts("--- stage 4: frame 7 dropped -> 11 pictures, sequence_incomplete, n=7 holds frame 8");
        ++cases;
    }
    // F. Decode rc failure at frame 4: no Decode after it, the end Flush still runs, clean teardown.
    {
        Stage4Run r;
        Stub4 s(&r.a.s, &r.b.s);
        s.fail_at = 8; // only in the 12-frame pass
        const vdec::Stage4Result res = run4(s, r);
        assert(res.pass[0] == O::decode_failed && res.pass[1] == O::sequence_ok);
        check_pass_order(s, 0, 9, 2); // decode#0..8, then the Flush phase (one picture, then drained)
        assert(count_ops(s, "decode#9") == 0); // pass 1 stopped at 8; pass 2 has 6 frames
        assert(s.has("seq decode pass=1 frame=8 rc=0x811d0205") && s.has("result=decode_failed reason=decode_rc frame=8"));
        std::puts("--- stage 4: Decode rc 0x811d0205 at frame 8 -> no more Decodes, end Flush runs, clean, pass 2 runs");
        ++cases;
    }
    // G. Decode really faults at frame 3: recovered, stopped at once - no Flush, no teardown, no pass 2.
    {
        struct sigaction before{};
        sigaction(SIGSEGV, nullptr, &before);
        Stage4Run r;
        Stub4 s(&r.a.s, &r.b.s);
        s.fault_at = 3;
        const vdec::Stage4Result res = run4(s, r);
        assert(res.pass[0] == O::call_faulted && res.pass[1] == O::skipped && res.passes_run == 1);
        assert(s.ops.back() == "decode#3" && !count_ops(s, "flush") && !count_ops(s, "delete"));
        assert(s.has("step=decode#3 fault sig=11 addr=0x30") && s.has("stopped after=decode#3 how=faulted"));
        assert(s.has("done pass=1 stream=T12 result=call_faulted reason=decode#3"));
        assert(s.has("pass=2 skipped: pass 1 did not end with a clean teardown") && !s.has("teardown start"));
        assert(s.has("stage4 end pass1=call_faulted pass2=skipped"));
        struct sigaction now{};
        sigaction(SIGSEGV, nullptr, &now);
        assert(now.sa_handler == before.sa_handler);
        s.free_all();
        std::puts("--- stage 4: Decode faults at frame 3 -> recovered, stopped, no flush/teardown, pass 2 skipped");
        ++cases;
    }
    std::printf("vdec stage 4: %d cases passed\n", cases);
}

bool same_action(int sig, const struct sigaction &before)
{
    struct sigaction now{};
    sigaction(sig, nullptr, &now);
    return now.sa_handler == before.sa_handler && now.sa_flags == before.sa_flags;
}

} // namespace

int main()
{
    test_stage4();
    test_stage3();
    // 1. Module load fails and the library does not open: nothing resolved, nothing called.
    {
        Stub s;
        s.load_rc = static_cast<int>(0x805a1000);
        s.handle = static_cast<int>(0x80020002);
        assert(run(s) == vdec::Outcome::module_unavailable);
        s.print("module load fails");
        assert(s.has("step=sysmodule id=0x00cf rc=0x805a1000"));
        assert(s.has("step=library path=/sandbox/common/lib/libSceVideodec2.sprx rc=0x80020002"));
        assert(s.dlsym_calls == 0 && s.core_calls == 0 && g_query_calls == 0 && !s.has("step=resolve"));
    }
    // 2. A non-zero load code, but the library is in the process ("already loaded"): accepted.
    {
        Stub s;
        s.load_rc = 1;
        s.query = query_size;
        assert(run(s) == vdec::Outcome::query_ok && g_query_calls == 1);
        std::printf("--- load rc non-zero, library open: accepted, result query_ok\n");
    }
    // 3. The query symbol is missing: the other five are resolved and logged, nothing is called.
    {
        Stub s;
        s.missing = {vdec::kSymbols[0]};
        assert(run(s) == vdec::Outcome::query_unresolved && g_query_calls == 0);
        s.print("symbol missing");
        assert(s.has("sym=sceVideodec2QueryComputeMemoryInfo dlsym_rc=0x80020002 dlsym_addr=0x0 core_addr=0x0 "
                     "found=0 via=none"));
        for (std::size_t i = 1; i < vdec::kSymbolCount; ++i)
            assert(s.has((std::string("sym=") + vdec::kSymbols[i] + " dlsym_rc=0x00000000").c_str()));
        assert(s.dlsym_calls == 6 && s.core_calls == 1); // the core is asked only for what dlsym missed
    }
    // 4. dlsym finds nothing: every symbol through the core, as resolve() does.
    {
        Stub s;
        s.dlsym_finds = false;
        s.query = query_size;
        assert(run(s) == vdec::Outcome::query_ok);
        assert(s.dlsym_calls == 6 && s.core_calls == 6 && s.has("found=1 via=core"));
        std::printf("--- dlsym finds nothing: 6 of 6 through the core, result query_ok\n");
    }
    // 5. No handle but the module loaded: dlsym skipped, the core asked.
    {
        Stub s;
        s.handle = -1;
        s.query = query_size;
        assert(run(s) == vdec::Outcome::query_ok);
        assert(s.dlsym_calls == 0 && s.core_calls == 6 && s.has("dlsym_rc=skipped"));
        std::printf("--- no handle: dlsym skipped, the core asked, result query_ok\n");
    }
    // 6. The query returns an error: logged in hex, no size, stop.
    {
        Stub s;
        s.query = query_error;
        assert(run(s) == vdec::Outcome::query_failed && g_query_calls == 1);
        s.print("query returns an error");
        assert(s.has("step=query rc=0x811d0200") && !s.has("cpu_gpu_size"));
    }
    // 7. The query returns a size.
    {
        Stub s;
        s.query = query_size;
        assert(run(s) == vdec::Outcome::query_ok && g_query_calls == 1);
        s.print("query returns a size");
        assert(s.has("step=query rc=0x00000000 cpu_gpu_size=147456 (0x24000) size_after=24"));
        assert(s.lines.size() == 14); // start, sysmodule x2, library x2, 6 resolves, query x2, done
    }
    // 8. The pref file's text.
    {
        assert(vdec::parse_pref("vdec_probe 1\n") == 1 && vdec::parse_pref("1") == 1 && vdec::parse_pref("1\r\n") == 1);
        assert(vdec::parse_pref("vdec_probe 0") == 0 && vdec::parse_pref("") == 0 && vdec::parse_pref("2") == 0);
        assert(vdec::parse_pref("vdec_probe -1") == 0 && vdec::parse_pref("yes") == 0 && vdec::parse_pref("1 x") == 0);
        std::printf("--- pref parser: \"vdec_probe 1\" / \"1\" on; empty, 0, 2, -1, junk off\n");
    }

    // ---- Stage 2 ----
    const std::string pid_text = "pid=" + std::to_string(getpid());
    // 9. Context check + the whole path: core addresses verified inside the app's own module text,
    //    query -> 16K-aligned direct memory prot 0x33 -> queue -> decoder config -> decoder sizes; stop.
    {
        Stub2 s;
        assert(run2(s) == vdec::Outcome2::sizes_ok);
        s.print("stage 2: verified in the app, sizes logged");
        assert(s.has(("ctx where=start " + pid_text + " tid=0x1234 app0_title=PPSA99072 sandbox=yes").c_str()));
        assert(s.has("step=handle source=sysmodule rc=0x00000000 handle=0x2a"));
        assert(s.has("step=modinfo source=sysmodule handle=0x2a rc=0x00000000 name=libSceVideodec2.sprx segs=2"));
        assert(s.has("step=library path=/sandbox/common/lib/libSceVideodec2.sprx rc=0x0000002a kind=handle same_as_own=1"));
        assert(s.has("step=own_module handle=0x2a source=sysmodule name=libSceVideodec2.sprx"));
        for (std::size_t i = 0; i < vdec::kSymbolCount; ++i)
            assert(s.has((std::string("sym=") + vdec::kSymbols[i] + " dlsym_rc=0x80020003").c_str()));
        assert(s.has("via=core_read_of_app own_seg=0 in_own_text=1"));
        assert(!s.has("verified=0"));
        assert(s.has(("ctx where=verified " + pid_text + " own_handle=0x2a calls=3").c_str()));
        // every call logs the pid before and after, and that both are the start pid
        for (const char *step : {"query_compute", "alloc_direct", "map_direct", "alloc_queue", "query_decoder"})
        {
            assert(s.has((std::string("step=") + step + " calling " + pid_text).c_str()));
            assert(s.has((std::string("step=") + step + " returned rc=0x00000000 pid_before=").c_str()));
        }
        assert(!s.has("same_pid=0"));
        assert(s.has("step=query_compute rc=0x00000000 cpu_gpu_size=4805376 (0x495300) size_after=24"));
        assert(s.alloc_size == 0x498000 && s.map_prot == 0x33); // 0x495300 rounded up to 16K
        assert(s.has("step=alloc_direct size=4816896 (0x498000) align=0x4000 type=12"));
        assert(g_seen_cm.cpu_gpu_size == 0x498000 && g_seen_cm.cpu_gpu == reinterpret_cast<void *>(0x5500000000ull));
        assert(g_seen_config.size == 72 && g_seen_config.resource_type == 1 && g_seen_config.codec_type == 1 &&
               g_seen_config.profile == 100 && g_seen_config.max_level == 51 && g_seen_config.max_width == 1920 &&
               g_seen_config.max_height == 1088 && g_seen_config.max_dpb_frames == 4 &&
               g_seen_config.pipeline_depth == 1 && g_seen_config.compute_queue == 0x7700001000ull);
        assert(s.has("sizes cpu_size=2757172 (0x2a1234, 16K 2768896) gpu_size=18874368 (0x1200000, 16K 18874368)"));
        assert(s.has("sizes max_frame_size=3342336 (0x330000, 16K 3342336) frame_alignment=256 compute_cpu_gpu=4816896"));
        assert(s.lines.back().rfind("vdec-probe done result=sizes_ok " + pid_text, 0) == 0);
        const std::vector<std::string> order = {"query", "alloc", "map", "queue", "decmem"};
        assert(g_calls.order == order); // Create, Decode, Delete never (forbidden_fn aborts)
    }
    // 10. dlsym on the app's own handle works: via=dlsym, compared with the core's answer.
    {
        Stub2 s;
        s.dlsym_finds = true;
        assert(run2(s) == vdec::Outcome2::sizes_ok);
        assert(s.has("dlsym_rc=0x00000000") && s.has("match=1 ") && s.has("via=dlsym own_seg=0 in_own_text=1"));
        std::printf("--- stage 2: own dlsym works: via=dlsym match=1, sizes_ok\n");
    }
    // 11. Context NOT proven: the core's addresses fall outside the app's own module. Blocked, nothing called.
    {
        Stub2 s;
        s.cover_functions();
        s.core_offset = 0x100000000ull;
        assert(run2(s) == vdec::Outcome2::blocked_context);
        s.print("stage 2: core address outside the app's own module -> blocked");
        assert(s.has("in_own_text=0") && s.has("verified=0"));
        assert(s.has("done result=blocked_context reason=sceVideodec2QueryComputeMemoryInfo_not_in_own_text"));
        assert(g_calls.order.empty() && g_calls.query == 0);
    }
    // 12. The app cannot name its own module (module info fails, not in its list): blocked, nothing resolved or called.
    {
        Stub2 s;
        s.info_rc = static_cast<int>(0x80020016);
        s.list_has = false;
        s.open_rc = static_cast<int>(0x80020002);
        assert(run2(s) == vdec::Outcome2::blocked_context);
        s.print("stage 2: own module unknown -> blocked");
        assert(s.has("step=library path=/sandbox/common/lib/libSceVideodec2.sprx rc=0x80020002 kind=error same_as_own=0"));
        assert(s.has("done result=blocked_context reason=own_module_unknown") && !s.has("step=resolve"));
        assert(g_calls.query == 0);
    }
    // 13. Guard recovery: the query really segfaults; the guard logs it with the pid seen inside the
    //     fault, the process lives on, nothing after it runs, and SIGSEGV's old handler is back.
    {
        struct sigaction before{};
        sigaction(SIGSEGV, nullptr, &before);
        Stub2 s;
        s.fns[0] = reinterpret_cast<void *>(&s2_query_fault);
        assert(run2(s) == vdec::Outcome2::call_faulted);
        s.print("stage 2: the query faults -> recovered");
        assert(s.has(("step=query_compute fault sig=11 addr=0x10 handler_" + pid_text + " pid_before=").c_str()));
        assert(s.has("recovered=1") && s.has("done result=call_faulted reason=query_compute"));
        assert(g_calls.query == 1 && g_calls.order.empty()); // no allocation after the fault
        assert(same_action(SIGSEGV, before));
        // and a second guarded run in the same process still works
        Stub2 again;
        assert(run2(again) == vdec::Outcome2::sizes_ok);
        std::printf("--- stage 2: after the recovered fault a second run reaches sizes_ok\n");
    }
    // 14. Hang watch: the query takes 600 ms against a 150 ms timeout. The watch logs the timeout and
    //     the done line while the call is still running; the late return is logged; nothing after it.
    {
        Stub2 s;
        s.fns[0] = reinterpret_cast<void *>(&s2_query_slow);
        s.timeout = 150;
        assert(run2(s) == vdec::Outcome2::call_hung);
        s.print("stage 2: the query hangs past the timeout");
        std::size_t t = 0, d = 0, late = 0;
        for (std::size_t i = 0; i < s.lines.size(); ++i)
        {
            if (s.lines[i].find("step=query_compute timeout after 150 ms") != std::string::npos)
                t = i;
            if (s.lines[i].find("done result=call_hung step=query_compute") != std::string::npos)
                d = i;
            if (s.lines[i].find("step=query_compute returned late rc=0x00000000") != std::string::npos)
                late = i;
        }
        assert(t && d == t + 1 && late == d + 1 && late == s.lines.size() - 1);
        assert(g_calls.order.empty()); // no allocation after a hang
    }
    // 15. Allocation failure: logged with its rc, no map, no queue, no decoder query.
    {
        Stub2 s;
        s.alloc_rc = static_cast<int>(0x8002000c);
        assert(run2(s) == vdec::Outcome2::alloc_failed);
        s.print("stage 2: direct memory allocation fails");
        assert(s.has("step=alloc_direct size=4816896 (0x498000) align=0x4000 type=12 limit=0x300000000 rc=0x8002000c"));
        assert(s.has("done result=alloc_failed reason=allocate"));
        const std::vector<std::string> order = {"query", "alloc"};
        assert(g_calls.order == order && g_calls.queue == 0 && g_calls.decmem == 0);
    }
    // 16. Map failure: the physical range is released, nothing else runs.
    {
        Stub2 s;
        s.map_rc = static_cast<int>(0x80020016);
        assert(run2(s) == vdec::Outcome2::alloc_failed);
        assert(s.release_calls == 1 && s.has("step=release_direct phys=0x10000000 rc=0x00000000"));
        assert(s.has("done result=alloc_failed reason=map") && g_calls.queue == 0);
        std::printf("--- stage 2: map fails -> released, alloc_failed, no queue\n");
    }
    // 17. The queue fails: rc logged, no decoder query.
    {
        Stub2 s;
        s.fns[1] = reinterpret_cast<void *>(&s2_queue_error);
        s.cover_functions();
        assert(run2(s) == vdec::Outcome2::queue_failed);
        assert(s.has("step=alloc_queue rc=0x811d0103") && g_calls.decmem == 0);
        std::printf("--- stage 2: queue fails rc=0x811d0103 -> queue_failed, no decoder query\n");
    }
    // 18. Helpers: the 16K rounding, the module name match, segment checks need the exec bit.
    {
        assert(vdec::align16k(0x495300) == 0x498000 && vdec::align16k(0x4000) == 0x4000 && vdec::align16k(1) == 0x4000);
        assert(vdec::is_videodec2_name("libSceVideodec2.sprx") && vdec::is_videodec2_name("LIBSCEVIDEODEC2"));
        assert(!vdec::is_videodec2_name("libSceVideodec2Foo.sprx") && !vdec::is_videodec2_name("libSceVideodec.sprx"));
        vdec::ModuleView m;
        m.count = 2;
        m.seg[0] = {0x1000, 0x1000, 0x5};
        m.seg[1] = {0x3000, 0x1000, 0x3};
        assert(vdec::text_segment_of(m, 0x1800) == 0 && vdec::text_segment_of(m, 0x3800) == -1);
        assert(vdec::any_segment_of(m, 0x3800) == 1 && vdec::text_segment_of(m, 0x2000) == -1);
        std::printf("--- stage 2 helpers: align16k, name match, exec-segment check\n");
    }
    std::printf("vdec-probe-test: all 18 cases PASS (1-8 stage 1, 9-18 stage 2), plus the stage 3 and stage 4 cases above\n");
    return 0;
}
